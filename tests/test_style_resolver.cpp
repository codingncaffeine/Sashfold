#include "Test.h"

#include "css/Alignment.h"
#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "text/FontManager.h"

#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace sashfold;
using css::ComputedStyle;
using css::Display;
using css::LengthPercent;

namespace {

std::unique_ptr<dom::Document> g_document;
css::StyleMap g_styles;

dom::Element* find_by_id(dom::Node& node, std::string_view id)
{
    if (node.is_element()) {
        auto& element = static_cast<dom::Element&>(node);
        if (dom::Attr const* attribute = element.find_attribute("id"); attribute
            && attribute->value == id)
            return &element;
    }
    for (dom::Node* child : node.children()) {
        if (dom::Element* found = find_by_id(*child, id))
            return found;
    }
    return nullptr;
}

ComputedStyle const& style_of(std::string_view id)
{
    static ComputedStyle const fallback;
    dom::Element* element = find_by_id(*g_document, id);
    if (!element)
        return fallback;
    auto const it = g_styles.find(element);
    return it == g_styles.end() ? fallback : it->second;
}

bool close(float a, float b)
{
    return a > b - 0.01f && a < b + 0.01f;
}

// The prepared sheets are kept for the process, and a test runner or a
// page with frames compiles sheets from several threads at once: more
// distinct sheets than the cache keeps, compiled by eight threads together,
// so the cache evicts under every thread. Every set must come out with its
// rule; the sanitizer build sees a cache that is not held.
void test_prepared_sheets_from_many_threads()
{
    constexpr int threads = 8;
    constexpr int sheets = 100; // more than the cache keeps
    constexpr int rounds = 20;
    std::atomic<int> built { 0 };
    std::atomic<int> wrong { 0 };
    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            std::unique_ptr<dom::Document> document = html::parse_document(std::string_view("<!doctype html><p id=x>x</p>"));
            dom::Element* const x = find_by_id(*document, "x");
            for (int round = 0; round < rounds; ++round) {
                for (int i = 0; i < sheets; ++i) {
                    int const n = (i * 7 + t * 13 + round) % sheets;
                    css::SheetSource source;
                    source.text = "#x { margin-top: " + std::to_string(n) + "px } p { color: red }";
                    css::StyleSet const set({ source });
                    css::StyleMap const styles = css::resolve_styles(*document, set);
                    auto const it = styles.find(x);
                    if (it == styles.end() || it->second.margin_top.kind != LengthPercent::Kind::Px
                        || !close(it->second.margin_top.value, static_cast<float>(n)))
                        ++wrong;
                    ++built;
                }
            }
        });
    }
    for (std::thread& worker : workers)
        worker.join();
    CHECK_EQ(built.load(), threads * sheets * rounds);
    CHECK_EQ(wrong.load(), 0);
}

// css-cascade-5 §7.3: the keywords that roll the cascade back, and
// css-cascade-6 §3.5: @scope. Each element's colour says which rule won.
void test_rollback_and_scope()
{
    std::unique_ptr<dom::Document> document = html::parse_document(std::string_view(R"(<!doctype html>
<div id=origin class=origin><a id=link href=x>l</a></div>
<div id=by-layer>l</div>
<div id=by-layer-important>l</div>
<div id=attribute style="color: rgb(99, 0, 0); color: revert-layer">a</div>
<div id=by-rule>r</div>
<div id=chain>c</div>
<div id=cycle-parent><div id=cycle>c</div></div>
<div id=through-var>v</div>
<div id=wide><b id=wide-b>b</b></div>
<div class=scope id=scope-root><p id=in-scope>x</p><div class=limit id=limit><p id=past-limit>x</p></div></div>
<p id=out-of-scope>x</p>
<div class=near id=near-outer><div class=far id=near-inner><i id=nearest>i</i></div></div>
<div class=empty-scope id=empty-scope>e</div>
<div class=outer-scope><div class=inner-scope><u id=nested>u</u></div></div><div class=inner-scope><u id=not-nested>u</u></div>
<div class=bare id=bare>b</div>
)"));
    css::SheetSource page;
    page.text = R"CSS(
#origin { color: rgb(1, 0, 0) }
#link { color: rgb(2, 0, 0); color: revert }
@layer low, high;
@layer low { #by-layer { color: rgb(3, 0, 0) } #by-layer-important { color: rgb(4, 0, 0) } }
@layer high { #by-layer { color: rgb(90, 0, 0); color: revert-layer } }
#by-layer-important { color: rgb(91, 0, 0) }
@layer high { #by-layer-important { color: revert-layer !important } }
#attribute { color: rgb(5, 0, 0) }
#by-rule { color: rgb(6, 0, 0) }
#by-rule { color: rgb(92, 0, 0); color: revert-rule }
#chain { color: rgb(7, 0, 0) }
#chain { color: rgb(93, 0, 0); color: revert-rule }
#chain { color: rgb(94, 0, 0); color: revert-rule }
#cycle-parent { color: rgb(8, 0, 0) }
@layer low { #cycle { color: rgb(95, 0, 0) } }
@layer high { #cycle { color: revert-layer } }
@layer low { #cycle { color: revert-rule !important } }
#through-var { color: rgb(9, 0, 0) }
#through-var { --how: revert-rule; color: var(--missing, revert-rule) }
#wide { margin-left: 7px; all: revert-layer; color: rgb(10, 0, 0) }
#wide-b { color: rgb(96, 0, 0); all: revert }

@scope (.scope) to (.limit) {
  p { color: rgb(11, 0, 0) }
  :scope { color: rgb(12, 0, 0) }
}
p { color: rgb(13, 0, 0) }
@scope (.near) { i { color: rgb(97, 0, 0) } }
@scope (.far) { i { color: rgb(14, 0, 0) } }
@scope (.near) { i { color: rgb(98, 0, 0) } }
@scope (.empty-scope) to (:scope) { :scope { color: rgb(99, 0, 0) } }
.empty-scope { color: rgb(15, 0, 0) }
@scope (.outer-scope) { @scope (.inner-scope) { u { color: rgb(16, 0, 0) } } }
@scope (.bare) { color: rgb(17, 0, 0) }
)CSS";
    css::StyleSet const set({ page });
    css::StyleMap const styles = css::resolve_styles(*document, set);
    auto const style_of = [&](std::string_view id) -> ComputedStyle const* {
        dom::Element* const element = find_by_id(*document, id);
        auto const it = element ? styles.find(element) : styles.end();
        return it == styles.end() ? nullptr : &it->second;
    };
    auto const color_of = [&](std::string_view id) {
        ComputedStyle const* const style = style_of(id);
        return style ? style->color : Color::rgb(255, 255, 255);
    };
    // revert: back to the built-in sheet, whose links have a colour of their own.
    CHECK(!(color_of("link") == Color::rgb(2, 0, 0)));
    CHECK(!(color_of("link") == Color::rgb(1, 0, 0)));
    CHECK(color_of("by-layer") == Color::rgb(3, 0, 0)); // the layer below
    CHECK(color_of("by-layer-important") == Color::rgb(4, 0, 0)); // an important one takes away what lies between, too
    CHECK(color_of("attribute") == Color::rgb(5, 0, 0)); // a style attribute is a layer of its own
    CHECK(color_of("by-rule") == Color::rgb(6, 0, 0));
    CHECK(color_of("chain") == Color::rgb(7, 0, 0)); // one rollback into another
    CHECK(color_of("cycle") == Color::rgb(8, 0, 0)); // two that roll back to each other: unset, the parent's
    CHECK(color_of("through-var") == Color::rgb(9, 0, 0)); // a keyword that only a var() fallback shows
    if (ComputedStyle const* const wide = style_of("wide")) {
        CHECK(wide->color == Color::rgb(10, 0, 0));
        CHECK(wide->margin_left.is_auto() || wide->margin_left.value == 0.0f); // all: revert-layer took the margin with it
    }
    if (ComputedStyle const* const bold = style_of("wide-b"))
        CHECK(bold->bold()); // all: revert leaves the built-in sheet's weight
    CHECK(color_of("in-scope") == Color::rgb(11, 0, 0)); // the scoped rule over a later one as specific: it is nearer
    CHECK(color_of("scope-root") == Color::rgb(12, 0, 0));
    CHECK(color_of("past-limit") == Color::rgb(13, 0, 0));
    CHECK(color_of("out-of-scope") == Color::rgb(13, 0, 0));
    CHECK(color_of("nearest") == Color::rgb(14, 0, 0)); // the nearer root wins over the later rule
    CHECK(color_of("empty-scope") == Color::rgb(15, 0, 0)); // a root at its own end starts nothing
    CHECK(color_of("nested") == Color::rgb(16, 0, 0));
    CHECK(!(color_of("not-nested") == Color::rgb(16, 0, 0)));
    CHECK(color_of("bare") == Color::rgb(17, 0, 0)); // declarations straight in the block are the root's
}

// css-nesting-1 and css-cascade-5's layers: each element's colour says
// which rule won.
void test_nesting_and_layers()
{
    std::unique_ptr<dom::Document> document = html::parse_document(std::string_view(R"(<!doctype html>
<div class=card id=card><p id=in-card>x</p><span class=t id=title>t</span><b id=after-b>b</b></div>
<b id=lone-b>b</b>
<section id=sec><p id=sec-p>x</p></section>
<div class=a id=amp><i id=amp-i>i</i></div>
<div class="x y" id=xy>xy</div>
<div class=m id=media-nested>m</div>
<div class=decl id=decl-order>d</div>
<div class=before-gen id=pe>p</div>
<p id=bad-parent>b</p>
<div id=layered class=layered>l</div>
<div id=imp class=imp>i</div>
<div id=anon class=anon>a</div>
<div id=sub class=sub>s</div>
<div id=from-import class=from-import>f</div>
<div id=hint class=hint><font id=font color=#010203>f</font></div>
<div id=top-amp>t</div>
<div id=dotted>d</div>
<div class="forgive t1" id=forgive>f</div>
<ul id=has-outer><li id=has-inner><strong>s</strong></li></ul>
)"));
    css::SheetSource imported;
    imported.text = "@layer one { .from-import { color: rgb(70, 0, 0) } } .from-import { color: rgb(71, 0, 0) }";
    imported.layer = "imported";
    imported.layers_first = { "zero", "imported" };
    css::SheetSource page;
    page.text = R"CSS(
.card {
  color: rgb(1, 0, 0);
  p { color: rgb(2, 0, 0) }
  & > .t { color: rgb(3, 0, 0) }
  + b { color: rgb(4, 0, 0) }
  > b { color: rgb(5, 0, 0) }
}
section { p & { color: rgb(9, 9, 9) } & p { color: rgb(6, 0, 0) } }
.a { &:has(i) { color: rgb(7, 0, 0) } .b, i { color: rgb(8, 0, 0) } }
.x { &.y { color: rgb(10, 0, 0) } }
.m { color: rgb(11, 0, 0); @media (min-width: 1px) { color: rgb(12, 0, 0) } @media (max-width: 1px) { color: rgb(13, 0, 0) } }
.decl { color: rgb(14, 0, 0); & { color: rgb(15, 0, 0) } color: rgb(16, 0, 0) }
.before-gen::before { content: "x"; & { color: rgb(17, 0, 0) } }
.before-gen { color: rgb(18, 0, 0) }
p:bogus { color: red; & { color: red } }
#bad-parent { color: rgb(19, 0, 0) }

@layer base, theme;
@layer theme { #layered { color: rgb(20, 0, 0) } }
@layer base { .layered.layered.layered { color: rgb(21, 0, 0) } }
@layer base { #imp { color: rgb(22, 0, 0) !important } }
@layer theme { #imp { color: rgb(23, 0, 0) !important } }
#imp { color: rgb(24, 0, 0) !important }
@layer { .anon { color: rgb(25, 0, 0) } }
@layer { .anon { color: rgb(26, 0, 0) } }
.anon { color: rgb(27, 0, 0) }
@layer theme.inner { #sub { color: rgb(28, 0, 0) } }
@layer theme.inner { #dotted { color: rgb(32, 0, 0) } }
@layer theme { #dotted { color: rgb(33, 0, 0) !important } }
@layer theme.inner { #dotted { color: rgb(34, 0, 0) !important } }
.nowhere { :is(.t1, !&) { color: rgb(35, 0, 0) } }
li:has(strong) { :has(> &) { color: rgb(255, 0, 0) } }
#has-outer { color: rgb(36, 0, 0) }
@layer theme { .sub { color: rgb(29, 0, 0) } }
@layer zero { .from-import { color: rgb(72, 0, 0) } }
@layer x { #font { color: rgb(30, 0, 0) } }
& { color: rgb(31, 0, 0) }
#top-amp { color: inherit }
)CSS";
    css::StyleSet const set({ imported, page });
    css::StyleMap const styles = css::resolve_styles(*document, set);
    auto const color_of = [&](std::string_view id) {
        dom::Element* const element = find_by_id(*document, id);
        auto const it = element ? styles.find(element) : styles.end();
        return it == styles.end() ? Color::rgb(255, 255, 255) : it->second.color;
    };
    CHECK(color_of("card") == Color::rgb(1, 0, 0));
    CHECK(color_of("in-card") == Color::rgb(2, 0, 0)); // `p` is `& p`
    CHECK(color_of("title") == Color::rgb(3, 0, 0)); // `& > .t`
    CHECK(color_of("lone-b") == Color::rgb(4, 0, 0)); // `+ b` is `& + b`
    CHECK(color_of("after-b") == Color::rgb(5, 0, 0)); // `> b`
    CHECK(color_of("sec-p") == Color::rgb(6, 0, 0)); // `& p`; `p &` matches no section
    CHECK(color_of("amp") == Color::rgb(7, 0, 0)); // `&:has(i)`
    CHECK(color_of("amp-i") == Color::rgb(8, 0, 0)); // a list, each made relative
    CHECK(color_of("xy") == Color::rgb(10, 0, 0)); // `&.y` is `.x.y`
    CHECK(color_of("media-nested") == Color::rgb(12, 0, 0)); // a nested @media's declarations
    CHECK(color_of("decl-order") == Color::rgb(16, 0, 0)); // declarations after a nested rule come later
    CHECK(color_of("pe") == Color::rgb(18, 0, 0)); // `&` stands for no pseudo-element
    CHECK(color_of("bad-parent") == Color::rgb(19, 0, 0)); // an invalid parent takes its nested rules with it
    CHECK(color_of("layered") == Color::rgb(20, 0, 0)); // a later layer beats specificity
    CHECK(color_of("imp") == Color::rgb(22, 0, 0)); // !important: the earliest layer wins
    CHECK(color_of("anon") == Color::rgb(27, 0, 0)); // no layer beats every layer
    CHECK(color_of("sub") == Color::rgb(29, 0, 0)); // a layer's own rules beat its sublayers
    CHECK(color_of("from-import") == Color::rgb(71, 0, 0)); // the import's layer after `zero`, its own rules last in it
    CHECK(color_of("font") == Color::rgb(30, 0, 0)); // a presentational hint is below every layer
    CHECK(color_of("top-amp") == Color::rgb(31, 0, 0)); // `&` in no rule is :scope, the root
    CHECK(color_of("dotted") == Color::rgb(34, 0, 0)); // a dotted sublayer, which is EARLIER than its parent: its !important wins
    CHECK(color_of("forgive") == Color::rgb(35, 0, 0)); // `&` written in a dropped piece still counts: not made relative
    CHECK(color_of("has-outer") == Color::rgb(36, 0, 0)); // a :has() that `&` brings into a :has() matches nothing
}

// The states selectors-4 §9-§14 name: the document's (hover, press, focus,
// target) and the form controls' — each element's colour says which
// matched. Blink's vendor names are valid, so a list that names one keeps
// its other selectors.
void test_state_pseudo_classes()
{
    std::unique_ptr<dom::Document> document = html::parse_document(std::string_view(R"(<!doctype html>
<div id=card><span id=title>t</span></div>
<button id=pressed>p</button><button id=clicked>c</button><input id=typed>
<input type=checkbox id=box checked><input type=checkbox id=unboxed><input type=checkbox id=live>
<fieldset disabled><legend><input id=in-legend></legend><input id=fenced></fieldset>
<button id=off disabled>x</button><select id=sel required><option id=o1>a</option><option id=o2 value=b>b</option></select>
<input id=req required><input id=ro readonly><div id=editable contenteditable>e</div>
<input id=ph placeholder="hi"><input id=ph-full placeholder="hi" value=x>
<input type=email id=email value="nope"><input type=number id=num min=1 max=5 value=9>
<form id=form><input id=in-form required><button id=submit>s</button><button id=second>s</button></form>
<progress id=progress></progress><details id=details open><summary>s</summary></details>
<x-thing id=undefined-el></x-thing><x-made id=defined-el></x-made>
<p lang=en-GB><span id=english>en</span></p><p dir=rtl><span id=rtl>r</span></p>
<h2 id=target>t</h2>
<div id=vendor>v</div><div id=vendor2>v</div><div id=vendor3>v</div>
)"));
    auto const element = [&](std::string_view id) { return find_by_id(*document, id); };
    document->set_hovered(element("title"));
    document->set_active(element("pressed"));
    document->set_focused(element("typed"), false);
    document->set_target(element("target"));
    element("defined-el")->set_custom_defined(true);
    document->live_checked = [&](dom::Element const& e) -> std::optional<bool> {
        if (&e == element("live"))
            return true;
        return std::nullopt;
    };
    css::SheetSource sheet;
    sheet.text = R"CSS(
#card:hover { color: rgb(1, 0, 0) }
#title:hover { background-color: rgb(1, 1, 1) }
#pressed:active { color: rgb(2, 0, 0) }
#clicked:active { color: rgb(255, 0, 0) }
#typed:focus { color: rgb(3, 0, 0) }
#typed:focus-visible { background-color: rgb(3, 3, 3) }
:checked { color: rgb(4, 0, 0) }
#unboxed:not(:checked) { color: rgb(5, 0, 0) }
:disabled { color: rgb(6, 0, 0) }
#in-legend:enabled { color: rgb(7, 0, 0) }
#sel:required { color: rgb(8, 0, 0) }
#req:invalid { background-color: rgb(8, 8, 8) }
#ro:read-only { color: rgb(9, 0, 0) }
#editable:read-write { color: rgb(10, 0, 0) }
#ph:placeholder-shown { color: rgb(11, 0, 0) }
#ph-full:placeholder-shown { color: rgb(255, 0, 0) }
#email:invalid { color: rgb(12, 0, 0) }
#num:out-of-range { color: rgb(13, 0, 0) }
#form:invalid { color: rgb(14, 0, 0) }
#submit:default { color: rgb(15, 0, 0) }
#second:default { color: rgb(255, 0, 0) }
#progress:indeterminate { color: rgb(16, 0, 0) }
#details:open { color: rgb(17, 0, 0) }
#undefined-el:not(:defined) { color: rgb(18, 0, 0) }
#defined-el:defined { color: rgb(19, 0, 0) }
:lang(en) { color: rgb(20, 0, 0) }
:dir(rtl) { color: rgb(21, 0, 0) }
:target { color: rgb(22, 0, 0) }
input:-webkit-autofill, #vendor { color: rgb(23, 0, 0) }
::-webkit-scrollbar-thumb:hover, #vendor2 { color: rgb(24, 0, 0) }
::part(label), #vendor3 { color: rgb(25, 0, 0) }
#o2:checked { background-color: rgb(26, 0, 0) }
#o1:checked { background-color: rgb(27, 0, 0) }
)CSS";
    css::StyleSet const set({ sheet });
    css::StyleMap const styles = css::resolve_styles(*document, set);
    auto const style_of_id = [&](std::string_view id) -> ComputedStyle const& {
        static ComputedStyle const fallback;
        auto const it = styles.find(element(id));
        return it == styles.end() ? fallback : it->second;
    };
    auto const color_of = [&](std::string_view id) { return style_of_id(id).color; };
    CHECK(color_of("card") == Color::rgb(1, 0, 0)); // an ancestor of the hovered element is hovered
    CHECK(style_of_id("title").background_color == Color::rgb(1, 1, 1));
    CHECK(color_of("pressed") == Color::rgb(2, 0, 0));
    CHECK(color_of("clicked") != Color::rgb(255, 0, 0));
    CHECK(color_of("typed") == Color::rgb(3, 0, 0));
    CHECK(style_of_id("typed").background_color == Color::rgb(3, 3, 3)); // a text field shows its focus
    CHECK(color_of("box") == Color::rgb(4, 0, 0));
    CHECK(color_of("unboxed") == Color::rgb(5, 0, 0));
    CHECK(color_of("live") == Color::rgb(4, 0, 0)); // the host's checkedness, not the attribute
    CHECK(color_of("fenced") == Color::rgb(6, 0, 0)); // a disabled fieldset disables what it holds
    CHECK(color_of("in-legend") == Color::rgb(7, 0, 0)); // but not its first legend
    CHECK(color_of("off") == Color::rgb(6, 0, 0));
    CHECK(color_of("sel") == Color::rgb(8, 0, 0));
    CHECK(style_of_id("req").background_color == Color::rgb(8, 8, 8)); // required and empty
    CHECK(color_of("ro") == Color::rgb(9, 0, 0));
    CHECK(color_of("editable") == Color::rgb(10, 0, 0));
    CHECK(color_of("ph") == Color::rgb(11, 0, 0));
    CHECK(color_of("ph-full") != Color::rgb(255, 0, 0));
    CHECK(color_of("email") == Color::rgb(12, 0, 0));
    CHECK(color_of("num") == Color::rgb(13, 0, 0));
    CHECK(color_of("form") == Color::rgb(14, 0, 0)); // a control in it is invalid
    CHECK(color_of("submit") == Color::rgb(15, 0, 0)); // the form's first submit button
    CHECK(color_of("second") != Color::rgb(255, 0, 0));
    CHECK(color_of("progress") == Color::rgb(16, 0, 0));
    CHECK(color_of("details") == Color::rgb(17, 0, 0));
    CHECK(color_of("undefined-el") == Color::rgb(18, 0, 0));
    CHECK(color_of("defined-el") == Color::rgb(19, 0, 0));
    CHECK(color_of("english") == Color::rgb(20, 0, 0));
    CHECK(color_of("rtl") == Color::rgb(21, 0, 0));
    CHECK(color_of("target") == Color::rgb(22, 0, 0));
    CHECK(color_of("vendor") == Color::rgb(23, 0, 0));
    CHECK(color_of("vendor2") == Color::rgb(24, 0, 0));
    CHECK(color_of("vendor3") == Color::rgb(25, 0, 0));
    CHECK(style_of_id("o1").background_color == Color::rgb(27, 0, 0)); // none selected: the first is
    CHECK(style_of_id("o2").background_color != Color::rgb(26, 0, 0));
}

// ::placeholder (css-pseudo-4 §4.4) and its vendor spellings: a field's
// placeholder text is cascaded from the field, which it inherits from;
// an element that is no field, or a field no rule addresses, has none.
// Which half of a field's built-in face the page took: its border, its
// background, both — `border: none` is a border.
void test_placeholder_and_field_faces()
{
    std::unique_ptr<dom::Document> document = html::parse_document(std::string_view(R"(<!doctype html>
<input id=a placeholder=p><textarea id=b placeholder=p></textarea><input id=c placeholder=p><div id=d></div>
<input id=e style="border: none"><input id=f style="background: transparent"><input id=g>
)"));
    css::SheetSource sheet;
    sheet.text = R"CSS(
input { color: rgb(9, 9, 9) }
#a::placeholder { color: rgb(1, 2, 3); opacity: 0.5 }
#b::-webkit-input-placeholder { color: transparent }
#d::placeholder { color: red }
)CSS";
    css::StyleSet const set({ sheet });
    css::StyleMap const styles = css::resolve_styles(*document, set);
    auto const style_of = [&](std::string_view id) -> ComputedStyle const& { return styles.at(find_by_id(*document, id)); };
    if (CHECK(style_of("a").placeholder)) {
        CHECK(style_of("a").placeholder->color == Color::rgb(1, 2, 3));
        CHECK_EQ(style_of("a").placeholder->opacity, 0.5f);
    }
    if (CHECK(style_of("b").placeholder))
        CHECK_EQ(static_cast<int>(style_of("b").placeholder->color.a), 0);
    CHECK(!style_of("c").placeholder);
    CHECK(!style_of("d").placeholder);
    CHECK(style_of("e").author_border && !style_of("e").author_background);
    CHECK(!style_of("f").author_border && style_of("f").author_background);
    CHECK(!style_of("g").author_border && !style_of("g").author_background);
}

} // namespace

// The image values and the properties of css-images: a <position> in its
// forms, object-fit's two keywords, the view box, the inherited rendering
// hints, and what the functions that make an image of others come to.
void test_image_values()
{
    std::unique_ptr<dom::Document> document = html::parse_document(std::string_view(R"(<!doctype html>
<style>
  #edges { object-position: bottom 10% right 20px }
  #three { object-position: 30px 40px; object-position: left 4px top }
  #fit { object-fit: scale-down cover }
  #fit-alone { object-fit: cover; object-fit: fill contain }
  #view { object-view-box: xywh(1px 2px 30% 40px) }
  #view-bad { object-view-box: inset(5px); object-view-box: circle(3px) }
  #hints { image-rendering: pixelated; image-orientation: none; image-resolution: snap 192dpi }
  #one { background-image: linear-gradient(green) }
  #method { background-image: linear-gradient(in oklch longer hue, red, blue), linear-gradient(in srgb, red, blue) }
  #late { background-image: radial-gradient(at top 0px, red, blue) }
  #flat { background-image: image(rgb(0 128 0)) }
  #set { background-image: image-set("a.png" calc(2x * 3), url(b.png) type("image/x-nothing"), url(c.png) 1x) }
  #set-bad { background-image: image-set(url(a.png) calc(2 * 3)) }
  #fade { background-image: cross-fade(25% red, blue) }
  #slice { border-image-slice: calc(sign(5px) * 30%) fill }
</style>
<div id=edges></div><div id=three></div><div id=fit></div><div id=fit-alone></div><div id=view></div><div id=view-bad></div>
<div id=hints><p id=hinted></p></div><div id=one></div><div id=method></div><div id=late></div><div id=flat></div>
<div id=set></div><div id=set-bad></div><div id=fade></div><div id=slice></div>)"));
    css::StyleMap const styles = css::resolve_styles(*document);
    auto const of = [&](std::string_view id) -> ComputedStyle const& { return styles.at(find_by_id(*document, id)); };
    using Kind = css::LengthPercent::Kind;
    // An edge with its offset is measured from that edge.
    CHECK(of("edges").object_position_x.kind == Kind::Calc && close(of("edges").object_position_x.value, -20)
        && close(of("edges").object_position_x.percent, 100));
    CHECK(of("edges").object_position_y.kind == Kind::Percent && close(of("edges").object_position_y.value, 90));
    // A position has no three-value form: the declaration before it stands.
    CHECK(close(of("three").object_position_x.value, 30) && close(of("three").object_position_y.value, 40));
    CHECK(of("fit").object_fit == css::ObjectFit::CoverScaleDown);
    CHECK(of("fit-alone").object_fit == css::ObjectFit::Cover);
    CHECK(of("view").object_view_box && of("view").object_view_box->kind == css::ObjectViewBox::Kind::Xywh
        && of("view").object_view_box->values[2].kind == Kind::Percent && close(of("view").object_view_box->values[3].value, 40));
    CHECK(of("view-bad").object_view_box && of("view-bad").object_view_box->kind == css::ObjectViewBox::Kind::Inset);
    // The three hints are inherited.
    ComputedStyle const& hinted = of("hinted");
    CHECK(hinted.image_rendering == css::ImageRendering::Pixelated && hinted.image_orientation_none);
    CHECK(hinted.image_resolution.snap && close(hinted.image_resolution.dppx, 2) && !hinted.image_resolution.from_image);
    CHECK(close(hinted.image_resolution.of(0, 1), 2) && close(hinted.image_resolution.of(0, 3), 1.5f));
    CHECK(!of("edges").image_orientation_none && of("edges").image_resolution.usual());
    // One stop alone is a flat color, kept as two for the painter.
    ComputedStyle const& one = of("one");
    CHECK(one.background_images && one.background_images->size() == 1 && one.background_images->front().gradient
        && one.background_images->front().gradient->single_stop && one.background_images->front().gradient->stops.size() == 2);
    // A method is said back when it is not what the stops mix in anyway.
    ComputedStyle const& method = of("method");
    CHECK(method.background_images && method.background_images->size() == 2);
    if (method.background_images && method.background_images->size() == 2) {
        CHECK((*method.background_images)[0].gradient->method_said);
        CHECK(!(*method.background_images)[1].gradient->method_said);
    }
    // Nothing follows the position of a radial gradient.
    CHECK(!of("late").background_images);
    ComputedStyle const& flat = of("flat");
    CHECK(flat.background_images && flat.background_images->front().flat && flat.background_images->front().gradient
        && flat.background_images->front().gradient->stops.front().color == Color::rgb(0, 128, 0));
    // Every option of a set is kept; the one shown is the least that is
    // enough of those that can be read.
    ComputedStyle const& set = of("set");
    CHECK(set.background_images && set.background_images->front().set && set.background_images->front().set->options.size() == 3);
    if (set.background_images && set.background_images->front().set && set.background_images->front().set->options.size() == 3) {
        css::BackgroundImage const& shown = set.background_images->front();
        CHECK(shown.url.ends_with("c.png") && close(shown.resolution, 1));
        CHECK(close(shown.set->options[0].resolution, 6) && shown.set->options[1].type == std::optional<std::string>("image/x-nothing"));
    }
    CHECK(!of("set-bad").background_images); // a number is no resolution
    // Colors alone fade into the one color they make.
    ComputedStyle const& fade = of("fade");
    CHECK(fade.background_images && fade.background_images->front().fade && fade.background_images->front().fade->parts.size() == 2);
    if (fade.background_images && fade.background_images->front().gradient)
        CHECK(fade.background_images->front().gradient->stops.front().color == Color::rgb(64, 0, 191));
    ComputedStyle const& slice = of("slice");
    CHECK(slice.border_image && slice.border_image->fill && slice.border_image->slice[0].length.kind == Kind::Percent
        && close(slice.border_image->slice[0].length.value, 30));
}

int main()
{
    test_image_values();
    test_prepared_sheets_from_many_threads();
    test_nesting_and_layers();
    test_rollback_and_scope();
    test_state_pseudo_classes();
    test_placeholder_and_field_faces();
    g_document = html::parse_document(std::string_view(R"(
<!doctype html>
<html><head><style>
  body { color: rgb(20, 30, 40); font-size: 20px }
  .boxed { margin: 1em 2em; padding: 4px; border: 2px solid red; width: 50% }
  #special { color: #abc; background-color: #11223380 }
  p { margin-top: 5px !important }
  p { margin-top: 9px }
  .quiet { color: blue }
  p.quiet { color: green }
  #deep em { font-size: 150% }
  .sized { font-size: 2em; line-height: 1.5 }
  .hidden { display: none }
  .units { margin: 1in 2.54cm 10mm 1pc; padding: 4Q 1.5pt 0 0 }
  .bounds { min-width: 5px; max-width: none; min-height: 1em; max-height: 50% }
  #gen { quotes: "<" ">" "«" "»" }
  #gen::before { content: "B" attr(data-x) open-quote; color: red }
  #gen::after { content: close-quote " Z"; display: block }
  #plainq::before { content: open-quote open-quote close-quote close-quote }
  #nogen::before { content: none }
  #url::before { content: url(x.png) }
  #normal::before { color: red }
  #legacy:before { content: "L" }
  #legacy::before span, #legacy { color: blue }
  :root { --main: rgb(1, 2, 3); --gap: 4px 6px; --chain: var(--main); --loop-a: var(--loop-b); --loop-b: var(--loop-a) }
  #vars { color: var(--main); margin: var(--gap); padding-left: var(--missing, 7px); background-color: var(--chain) }
  #vars-child { --main: rgb(9, 9, 9); color: var(--main) }
  #vars-grandchild { background-color: var(--main); padding-top: var(--missing) }
  #vars-loop { color: var(--loop-a, rgb(5, 5, 5)) }
  #vars-initial { --main: initial; color: var(--main, rgb(8, 8, 8)) }
  #calc { width: calc(100% - 20px); margin-left: calc(2em + 4px); padding-top: calc(10px * 2); padding-bottom: calc((10px + 5px) / 3);
          height: 50vh; min-width: min(100px, 50px); max-width: clamp(10px, 5px, 20px); margin-top: max(10%, 30%); margin-right: calc(3em * 2 - 6px) }
  #ratio-a { aspect-ratio: 16 / 9; object-fit: cover; object-position: left 25% }
  #ratio-b { aspect-ratio: auto 2; object-fit: scale-down; object-position: 10px }
  #ratio-c { aspect-ratio: 4 / 0; object-fit: sideways; object-position: bottom right }
  #ratio-d { aspect-ratio: 3 / 2 1; object-position: left right }
  #ratio-e { aspect-ratio: 1.5 auto; object-fit: CONTAIN; object-position: center top }
  #ratio-parent { aspect-ratio: 2 / 1; object-fit: none }
  #viewport-units { width: 50dvw; height: 50svh; min-height: 10lvh; max-height: calc(100dvh - 68px); margin-left: 10vi; margin-top: 10vb;
                    min-width: 10dvmin; max-width: 10svmax; padding-left: 10LVW; padding-top: 5xvh; padding-right: 5dvx }
  #calc-bad { width: calc(10px * 10px); height: calc(10px + 5); margin-top: calc(5px }
</style></head>
<body id="body">
  <p id="plain">plain</p>
  <div id="boxed" class="boxed">boxed</div>
  <p id="special" class="quiet">special</p>
  <p id="quiet" class="quiet" style="color: brown">styled</p>
  <div id="deep"><em id="em">big</em></div>
  <span id="sized" class="sized">sized</span>
  <div id="hidden" class="hidden">gone</div>
  <div id="units" class="units">units</div>
  <div id="bounds" class="bounds">bounds</div>
  <h1 id="h1">title</h1>
  <a id="link" href="/x">link</a>
  <pre id="pre">   pre   </pre>
  <ul id="ul"><li id="li">item</li></ul>
  <div id="gen" data-x="attr">gen</div>
  <div id="plainq">q</div>
  <div id="nogen">n</div>
  <div id="url">u</div>
  <div id="normal">n</div>
  <div id="legacy">l</div>
  <div id="vars"><div id="vars-child"><span id="vars-grandchild">g</span></div></div>
  <div id="vars-loop">l</div>
  <div id="vars-initial">i</div>
  <div id="calc">c</div>
  <div id="calc-bad">b</div>
  <div id="viewport-units">u</div>
  <div id="ratio-a"></div><div id="ratio-b"></div><div id="ratio-c"></div><div id="ratio-d"></div><div id="ratio-e"></div>
  <div id="ratio-parent"><div id="ratio-child"></div></div>
</body></html>)"));
    g_styles = css::resolve_styles(*g_document);

    // --- aspect-ratio, object-fit, object-position -----------------------------
    {
        using css::ObjectFit;
        using Kind = css::LengthPercent::Kind;
        ComputedStyle const& a = style_of("ratio-a");
        CHECK(close(a.aspect_ratio.ratio, 16.0f / 9.0f) && !a.aspect_ratio.with_auto);
        CHECK(a.object_fit == ObjectFit::Cover);
        CHECK(a.object_position_x.kind == Kind::Percent && close(a.object_position_x.value, 0));
        CHECK(a.object_position_y.kind == Kind::Percent && close(a.object_position_y.value, 25));
        // `auto` beside a ratio, in either order; one number is over one.
        ComputedStyle const& b = style_of("ratio-b");
        CHECK(close(b.aspect_ratio.ratio, 2) && b.aspect_ratio.with_auto);
        CHECK(b.object_fit == ObjectFit::ScaleDown);
        // One position is the horizontal one; the other stays in the middle.
        CHECK(b.object_position_x.kind == Kind::Px && close(b.object_position_x.value, 10));
        CHECK(b.object_position_y.kind == Kind::Percent && close(b.object_position_y.value, 50));
        ComputedStyle const& e = style_of("ratio-e");
        CHECK(close(e.aspect_ratio.ratio, 1.5f) && e.aspect_ratio.with_auto);
        CHECK(e.object_fit == ObjectFit::Contain);
        CHECK(close(e.object_position_x.value, 50) && close(e.object_position_y.value, 0));
        // A ratio with a zero in it is no ratio and behaves as auto; a fit
        // that is no keyword is dropped; two keywords come in either order.
        ComputedStyle const& c = style_of("ratio-c");
        CHECK(close(c.aspect_ratio.ratio, 0) && c.aspect_ratio.with_auto);
        CHECK(c.object_fit == ObjectFit::Fill);
        CHECK(close(c.object_position_x.value, 100) && close(c.object_position_y.value, 100));
        // What is not the grammar is dropped whole: the initial values stand.
        ComputedStyle const& d = style_of("ratio-d");
        CHECK(close(d.aspect_ratio.ratio, 0) && d.aspect_ratio.with_auto);
        CHECK(close(d.object_position_x.value, 50) && close(d.object_position_y.value, 50));
        // None of the three is inherited.
        ComputedStyle const& child = style_of("ratio-child");
        CHECK(close(style_of("ratio-parent").aspect_ratio.ratio, 2));
        CHECK(close(child.aspect_ratio.ratio, 0) && child.object_fit == ObjectFit::Fill);
    }

    // --- calc(), min(), max(), clamp(), the viewport units ---------------------
    {
        ComputedStyle const& c = style_of("calc");
        CHECK(c.width.kind == LengthPercent::Kind::Calc && close(c.width.percent, 100) && close(c.width.value, -20));
        CHECK(c.margin_left.kind == LengthPercent::Kind::Px && close(c.margin_left.value, 44)); // 2em of 20px, plus 4
        CHECK(close(c.padding_top.value, 20));
        CHECK(close(c.padding_bottom.value, 5)); // (10 + 5) / 3
        CHECK(c.height.kind == LengthPercent::Kind::Px && close(c.height.value, 384)); // 50vh of the default 768
        CHECK(close(c.min_width.value, 50));
        CHECK(close(c.max_width.value, 10)); // clamp holds 5 up to its 10 floor
        CHECK(c.margin_top.kind == LengthPercent::Kind::Percent && close(c.margin_top.value, 30)); // max in one currency
        CHECK(close(c.margin_right.value, 114)); // 3em of 20 is 60, twice, less 6
        ComputedStyle const& bad = style_of("calc-bad");
        CHECK(bad.width.is_auto()); // a length times a length is no length
        CHECK(bad.height.is_auto()); // a length plus a number neither
        CHECK(close(bad.margin_top.value, 0)); // an unclosed calc is dropped by the parser
        // The small, large and dynamic viewport units are the plain ones
        // here, and vi and vb the width and the height: of the default
        // 1024 by 768.
        ComputedStyle const& u = style_of("viewport-units");
        CHECK(u.width.kind == LengthPercent::Kind::Px && close(u.width.value, 512));
        CHECK(u.height.kind == LengthPercent::Kind::Px && close(u.height.value, 384));
        CHECK(close(u.min_height.value, 76.8f));
        CHECK(close(u.max_height.value, 700));
        CHECK(close(u.margin_left.value, 102.4f));
        CHECK(close(u.margin_top.value, 76.8f));
        CHECK(close(u.min_width.value, 76.8f));
        CHECK(close(u.max_width.value, 102.4f));
        CHECK(close(u.padding_left.value, 102.4f)); // units are written in any case
        CHECK(close(u.padding_top.value, 0)); // no such units: the declarations are dropped
        CHECK(close(u.padding_right.value, 0));
    }

    // --- Custom properties and var() ------------------------------------------
    {
        ComputedStyle const& vars = style_of("vars");
        CHECK(vars.color == Color::rgb(1, 2, 3)); // var() from the root
        CHECK(close(vars.margin_top.value, 4) && close(vars.margin_right.value, 6)); // two tokens through a shorthand
        CHECK(close(vars.padding_left.value, 7)); // the fallback of a missing property
        CHECK(vars.background_color == Color::rgb(1, 2, 3)); // a custom property made of another
        ComputedStyle const& child = style_of("vars-child");
        CHECK(child.color == Color::rgb(9, 9, 9)); // its own value overrides the inherited one
        ComputedStyle const& grandchild = style_of("vars-grandchild");
        CHECK(grandchild.background_color == Color::rgb(9, 9, 9)); // custom properties inherit
        CHECK(close(grandchild.padding_top.value, 0)); // no value, no fallback: the declaration is dropped
        CHECK(style_of("vars-loop").color == Color::rgb(5, 5, 5)); // a cycle drops both; the fallback stands
        CHECK(style_of("vars-initial").color == Color::rgb(8, 8, 8)); // initial drops the inherited value
    }

    // --- Generated content: ::before and ::after ------------------------------
    {
        ComputedStyle const& gen = style_of("gen");
        if (CHECK(gen.generated && gen.generated->before && gen.generated->after)) {
            css::GeneratedBox const& before = *gen.generated->before;
            CHECK(before.text == "Battr<"); // the string, the attribute, the outer open quote
            CHECK(before.style.color == Color::rgb(255, 0, 0));
            CHECK(close(before.style.font_size, 20)); // inherited from the element
            CHECK(before.style.display == Display::Inline);
            css::GeneratedBox const& after = *gen.generated->after;
            CHECK(after.text == "> Z"); // the depth came back to the outer pair
            CHECK(after.style.display == Display::Block);
            CHECK(after.style.color == gen.color); // the ::before rule's color is its own
        }
        ComputedStyle const& plainq = style_of("plainq");
        if (CHECK(plainq.generated && plainq.generated->before))
            CHECK(plainq.generated->before->text == "“‘’”"); // the language's marks, nested
        CHECK(!style_of("nogen").generated); // content: none
        CHECK(!style_of("url").generated); // url() is not written: the declaration is dropped
        CHECK(!style_of("normal").generated); // no content: no box
        ComputedStyle const& legacy = style_of("legacy");
        if (CHECK(legacy.generated && legacy.generated->before))
            CHECK(legacy.generated->before->text == "L"); // the one-colon spelling
        // A pseudo-element anywhere but last invalidates its selector, and
        // with it the whole list: #legacy did not turn blue.
        CHECK(!(legacy.color == Color::rgb(0, 0, 255)));
    }

    // --- UA defaults ---------------------------------------------------------
    CHECK(style_of("body").display == Display::Block);
    CHECK(close(style_of("body").font_size, 20));
    CHECK(style_of("h1").display == Display::Block);
    CHECK(style_of("h1").bold());
    CHECK(close(style_of("h1").font_size, 40)); // 2em of body's 20px
    CHECK(close(style_of("h1").margin_top.value, 0.67f * 40)); // em of its own size
    CHECK(style_of("link").text_decoration_line == css::DecorationLine::Underline);
    CHECK(style_of("link").color.b == 238);
    CHECK(style_of("pre").white_space == css::WhiteSpace::Pre);
    CHECK(style_of("li").display == Display::ListItem);
    CHECK(style_of("ul").display == Display::Block);
    CHECK(style_of("hidden").display == Display::None);

    // --- Inheritance ---------------------------------------------------------
    CHECK(style_of("plain").color.r == 20);
    CHECK(style_of("plain").color.g == 30);
    CHECK(close(style_of("plain").font_size, 20));
    CHECK(style_of("plain").text_decoration_line == 0); // not inherited

    // --- Shorthands and units ------------------------------------------------
    {
        ComputedStyle const& boxed = style_of("boxed");
        CHECK(close(boxed.margin_top.value, 20)); // 1em at 20px
        CHECK(close(boxed.margin_right.value, 40)); // 2em
        CHECK(close(boxed.margin_bottom.value, 20));
        CHECK(close(boxed.margin_left.value, 40));
        CHECK(close(boxed.padding_top.value, 4));
        CHECK(close(boxed.border_top.width, 2));
        CHECK(boxed.border_top.style == css::BorderStyle::Solid);
        CHECK(boxed.border_left.color.r == 255); // red
        CHECK(boxed.width.kind == LengthPercent::Kind::Percent);
        CHECK(close(boxed.width.value, 50));
        // The absolute units, at 96 px to the inch.
        ComputedStyle const& units = style_of("units");
        CHECK(close(units.margin_top.value, 96)); // 1in
        CHECK(close(units.margin_right.value, 96)); // 2.54cm
        CHECK(close(units.margin_bottom.value, 96.0f / 25.4f * 10)); // 10mm
        CHECK(close(units.margin_left.value, 16)); // 1pc
        CHECK(close(units.padding_top.value, 96.0f / 101.6f * 4)); // 4Q
        CHECK(close(units.padding_right.value, 2)); // 1.5pt
        // The size bounds: none and auto read as auto, lengths and percentages as themselves.
        ComputedStyle const& bounds = style_of("bounds");
        CHECK(bounds.min_width.kind == LengthPercent::Kind::Px);
        CHECK(close(bounds.min_width.value, 5));
        CHECK(bounds.max_width.is_auto());
        CHECK(close(bounds.min_height.value, 20)); // 1em of body's 20px
        CHECK(bounds.max_height.kind == LengthPercent::Kind::Percent);
        CHECK(close(bounds.max_height.value, 50));
        CHECK(style_of("plain").max_width.is_auto()); // the initial value
        CHECK(style_of("plain").min_width.is_auto());
    }

    // --- Hex colors ----------------------------------------------------------
    CHECK(style_of("special").color.r == 0xAA); // #abc expands
    CHECK(style_of("special").color.g == 0xBB);
    CHECK(style_of("special").background_color.a == 0x80); // 8-digit hex alpha

    // --- Cascade: importance, specificity, style attribute ------------------
    CHECK(close(style_of("plain").margin_top.value, 5)); // !important beats later rule
    CHECK(style_of("special").color.r == 0xAA); // #special (1,0,0) beats p.quiet (0,1,1)
    CHECK(style_of("quiet").color.r == 165); // style attribute brown beats sheets
    CHECK(style_of("quiet").color.g == 42);

    // --- Percentage font-size against the parent ----------------------------
    CHECK(close(style_of("em").font_size, 30)); // 150% of 20px
    CHECK(style_of("em").font_style == css::FontStyle::Italic); // UA em rule

    // --- em on font-size uses parent; line-height number scales own ---------
    CHECK(close(style_of("sized").font_size, 40)); // 2em of 20
    CHECK(close(style_of("sized").line_height_px(), 60)); // 1.5 x 40

    // --- font-family: lists, strings, spaced identifiers, inheritance ---------
    g_document = html::parse_document(std::string_view(R"(
<!doctype html>
<html><head><style>
  body { font-family: "Times New Roman", Georgia , serif }
  .sans { font-family: Segoe UI, sans-serif }
  .bad { font-family: "Foo" Bar }
  .empty { font-family: , serif }
</style></head>
<body>
  <p id="fam">x<span id="inherit">y</span></p>
  <p id="sans" class="sans">z</p>
  <p id="bad" class="bad">w</p>
  <p id="empty" class="empty">v</p>
  <pre id="pre">c</pre>
  <p id="code"><code id="code-inner">c</code></p>
</body></html>)"));
    g_styles = css::resolve_styles(*g_document);
    {
        auto const& families = style_of("fam").font_family;
        if (CHECK(families != nullptr) && CHECK_EQ(families->size(), 3u)) {
            CHECK_EQ((*families)[0], std::string("Times New Roman"));
            CHECK_EQ((*families)[1], std::string("Georgia"));
            CHECK_EQ((*families)[2], std::string("serif"));
        }
        CHECK(style_of("inherit").font_family == families); // shared down the tree
        auto const& sans = style_of("sans").font_family;
        if (CHECK(sans != nullptr) && CHECK_EQ(sans->size(), 2u)) {
            CHECK_EQ((*sans)[0], std::string("Segoe UI"));
            CHECK_EQ((*sans)[1], std::string("sans-serif"));
        }
        CHECK(style_of("bad").font_family == families); // invalid: the inherited list stays
        CHECK(style_of("empty").font_family == families);
        auto const& pre = style_of("pre").font_family;
        CHECK(pre != nullptr && pre->size() == 1 && (*pre)[0] == "monospace"); // UA rule
        auto const& code = style_of("code-inner").font_family;
        CHECK(code != nullptr && (*code)[0] == "monospace");
        CHECK(style_of("code").font_family == families);
    }

    // --- The CSS-wide keywords: inherit, initial, unset, all ---------------------
    g_document = html::parse_document(std::string_view(R"(<!doctype html>
<html><head><style>
  #parent { color: red; width: 100px; margin-left: 7px; border: 2px solid blue; font-size: 20px; text-align: center }
  #inh { width: inherit; margin: inherit; border-left: inherit; text-align: initial; font-size: inherit }
  #ini { color: initial; font-size: initial }
  #uns { color: unset; width: unset; text-align: unset }
  #all { all: initial }
  #allinh { all: inherit }
  #bcp { color: red; border: none }
  #bc { border-color: inherit; border-style: solid; color: green }
  p { font: inherit }
  #fs { font: 20px serif }
</style></head>
<body><div id="parent"><p id="inh">a</p><p id="ini">b</p><p id="uns">c</p><p id="all">d</p><p id="allinh">e</p></div>
<div id="bcp"><div id="bc">f</div></div><p id="fs">g</p></body></html>)"));
    g_styles = css::resolve_styles(*g_document);
    {
        css::ComputedStyle const& inh = style_of("inh");
        CHECK(inh.width.kind == css::LengthPercent::Kind::Px && close(inh.width.value, 100)); // the parent's
        CHECK(close(inh.margin_left.value, 7)); // a shorthand copies every side
        CHECK(close(inh.margin_top.value, 0));
        CHECK(close(inh.border_left.width, 2));
        CHECK(inh.border_left.color == Color::rgb(0, 0, 255));
        CHECK(close(inh.border_top.width, 0));
        CHECK(inh.text_align == css::TextAlign::Start); // initial, though the parent centers
        CHECK(close(inh.font_size, 20));
        css::ComputedStyle const& ini = style_of("ini");
        CHECK(ini.color == Color::rgb(0, 0, 0));
        CHECK(close(ini.font_size, 16));
        css::ComputedStyle const& uns = style_of("uns");
        CHECK(uns.color == Color::rgb(255, 0, 0)); // unset on an inherited property inherits
        CHECK(uns.width.is_auto()); // and resets one that does not
        CHECK(uns.text_align == css::TextAlign::Center);
        css::ComputedStyle const& all = style_of("all");
        CHECK(all.color == Color::rgb(0, 0, 0)); // all: initial resets the inherited too
        CHECK(all.display == css::Display::Inline); // the UA sheet's block gives way
        CHECK(close(all.font_size, 16));
        CHECK(close(all.margin_top.value, 0));
        css::ComputedStyle const& allinh = style_of("allinh");
        CHECK(allinh.width.kind == css::LengthPercent::Kind::Px && close(allinh.width.value, 100));
        CHECK(allinh.color == Color::rgb(255, 0, 0));
        CHECK(allinh.text_align == css::TextAlign::Center);
        CHECK(allinh.display == css::Display::Block); // the parent's
        // A parent's border color that was currentColor inherits as the
        // keyword — this element's own green, not the parent's red.
        CHECK(style_of("bc").border_top.color == Color::rgb(0, 128, 0));
        // A lower-ranked font: inherit does not undo a later shorthand's size.
        CHECK(close(style_of("fs").font_size, 20));
    }

    // --- hsl() and hsla() ------------------------------------------------------------
    g_document = html::parse_document(std::string_view(R"(<!doctype html>
<html><head><style>
  #a { color: hsl(60, 100%, 50%) }
  #b { color: hsl(120deg 100% 25%) }
  #c { color: hsla(240, 100%, 50%, 0.5) }
  #d { color: hsl(0.5turn 50% 50% / 20%) }
  #e { color: hsl(-60, 20%, 50%) }
  #f { color: hsl(60, 20%, 50%) }
  #g { color: hsl(10px, 1, 1) }
</style></head>
<body><p id="a">a</p><p id="b">b</p><p id="c">c</p><p id="d">d</p><p id="e">e</p><p id="f">f</p><p id="g">g</p></body></html>)"));
    g_styles = css::resolve_styles(*g_document);
    {
        CHECK(style_of("a").color == Color::rgb(255, 255, 0)); // yellow
        CHECK(style_of("b").color == Color::rgb(0, 128, 0)); // green, the modern syntax
        CHECK(style_of("c").color == Color::rgba(0, 0, 255, 128));
        CHECK(style_of("d").color == Color::rgba(64, 191, 191, 51)); // half a turn is 180: a cyan
        CHECK(style_of("e").color == Color::rgb(153, 102, 153)); // a negative hue wraps: 300
        CHECK(style_of("f").color == Color::rgb(153, 153, 102)); // the specification's own example
        CHECK(style_of("g").color == Color::rgb(0, 0, 0)); // a length is no hue: the declaration is ignored
    }

    // --- box-shadow and text-shadow ------------------------------------------------
    // The lengths in one run, a color and (for a box) inset in any order,
    // a list by commas; what breaks the grammar leaves the declaration out.
    g_document = html::parse_document(std::string_view(R"(<!doctype html>
<html><head><style>
  body { font-size: 10px; color: rgb(9, 9, 9) }
  #a { box-shadow: 1px 2px }
  #b { box-shadow: inset 1em 2px 3px -4px rgb(1, 2, 3), 5px 6px red }
  #c { box-shadow: 7px 8px; box-shadow: 1px 2px -3px }
  #d { box-shadow: 7px 8px; box-shadow: 1px }
  #e { box-shadow: 7px 8px; box-shadow: 1px 2px 3px 4px 5px }
  #f { text-shadow: 1px 2px 3px blue }
  #g { text-shadow: 7px 8px; text-shadow: 1px 2px 3px 4px }
  #h { text-shadow: 7px 8px; text-shadow: inset 1px 2px }
  #i { box-shadow: 1px 2px; box-shadow: none }
  #j { text-shadow: 1px 1px } #j span { color: blue }
  #k { box-shadow: 1px 2px calc(1em - 20px) }
</style></head>
<body><p id="a">a</p><p id="b">b</p><p id="c">c</p><p id="d">d</p><p id="e">e</p>
<p id="f">f <span id="fs">s</span></p><p id="g">g</p><p id="h">h</p><p id="i">i</p>
<p id="j">j <span id="js">s</span></p><p id="k">k</p></body></html>)"));
    g_styles = css::resolve_styles(*g_document);
    {
        auto const shadows = [](css::ComputedStyle const& style, bool box) -> css::Shadows {
            std::shared_ptr<css::Shadows const> const& list = box ? style.box_shadow : style.text_shadow;
            return list ? *list : css::Shadows {};
        };
        css::Shadows const a = shadows(style_of("a"), true);
        CHECK(a.size() == 1 && close(a[0].x, 1) && close(a[0].y, 2) && close(a[0].blur, 0) && a[0].current_color && !a[0].inset);
        css::Shadows const b = shadows(style_of("b"), true);
        CHECK(b.size() == 2);
        if (b.size() == 2) {
            CHECK(b[0].inset && close(b[0].x, 10) && close(b[0].blur, 3) && close(b[0].spread, -4) && b[0].color == Color::rgb(1, 2, 3));
            CHECK(!b[1].inset && close(b[1].x, 5) && b[1].color == Color::rgb(255, 0, 0) && !b[1].current_color);
        }
        // A negative blur, one length, five: the earlier declaration stands.
        for (char const* const id : { "c", "d", "e" }) {
            css::Shadows const kept = shadows(style_of(id), true);
            CHECK(kept.size() == 1 && close(kept[0].x, 7));
        }
        // A text shadow inherits; it has no spread and no inset.
        css::Shadows const fs = shadows(style_of("fs"), false);
        CHECK(fs.size() == 1 && close(fs[0].blur, 3) && fs[0].color == Color::rgb(0, 0, 255));
        CHECK(shadows(style_of("g"), false).size() == 1 && close(shadows(style_of("g"), false)[0].x, 7));
        CHECK(shadows(style_of("h"), false).size() == 1 && close(shadows(style_of("h"), false)[0].x, 7));
        CHECK(!style_of("i").box_shadow);
        // currentcolor inherits as the keyword: the span's own blue is drawn.
        css::Shadows const js = shadows(style_of("js"), false);
        CHECK(js.size() == 1 && js[0].current_color);
        // A blur a calc() comes to below zero is held at zero.
        css::Shadows const k = shadows(style_of("k"), true);
        CHECK(k.size() == 1 && close(k[0].blur, 0));
    }

    // --- currentcolor written in a border ----------------------------------------
    // The keyword is the element's color, whatever sets that color later in
    // the cascade (here the style attribute): the border follows it, as one
    // with no color written does.
    g_document = html::parse_document(std::string_view(R"(<!doctype html>
<html><head><style>
  p { color: red; border: 3px solid currentcolor }
  #b { border-color: currentcolor rgb(1, 2, 3) }
  #c { border-left-color: currentcolor }
</style></head>
<body><p id="a" style="color: blue">a</p><p id="b" style="color: lime">b</p><p id="c" style="color: purple">c</p></body></html>)"));
    g_styles = css::resolve_styles(*g_document);
    {
        CHECK(style_of("a").border_top.color == Color::rgb(0, 0, 255));
        CHECK(style_of("a").border_top.current_color);
        CHECK(style_of("b").border_top.color == Color::rgb(0, 255, 0));
        CHECK(style_of("b").border_bottom.color == Color::rgb(0, 255, 0));
        CHECK(style_of("b").border_right.color == Color::rgb(1, 2, 3));
        CHECK(!style_of("b").border_right.current_color);
        CHECK(style_of("c").border_left.color == Color::rgb(128, 0, 128));
    }

    // --- A border width is kept as declared, whatever the style is then --------
    // The initial width is medium; a width written while the style is none
    // stands when a later rule sets the style (a `border-0` utility before a
    // `border-solid` one), and a side that draws nothing is zero wide.
    g_document = html::parse_document(std::string_view(R"(<!doctype html>
<html><head><style>
  .zero { border-width: 0 }
  .solid { border-style: solid }
  #g { border-style: dashed }
  #h { border-top-width: 2px }
  #h { border-top-style: dotted }
  #i { border-top-width: 7px; border-top-width: initial; border-top-style: solid }
  hr.sep { border-width: 0; border-bottom-width: 1px; border-style: solid }
</style></head>
<body><p id="f" class="zero solid">f</p><p id="g">g</p><p id="h">h</p><p id="i">i</p><hr id="j" class="sep"></body></html>)"));
    g_styles = css::resolve_styles(*g_document);
    {
        css::ComputedStyle const& f = style_of("f");
        CHECK(f.border_top.style == css::BorderStyle::Solid);
        CHECK(close(f.border_top.width, 0));
        CHECK(close(f.border_left.width, 0));
        CHECK(close(style_of("g").border_top.width, 3)); // any style alone is medium wide
        CHECK(close(style_of("g").border_left.width, 3));
        CHECK(close(style_of("h").border_top.width, 2));
        CHECK(close(style_of("h").border_bottom.width, 0)); // no style: nothing drawn
        CHECK(close(style_of("i").border_top.width, 3)); // initial is medium
        css::ComputedStyle const& j = style_of("j");
        CHECK(close(j.border_top.width, 0));
        CHECK(close(j.border_bottom.width, 1));
    }

    // --- The border side longhands ---------------------------------------------
    g_document = html::parse_document(std::string_view(R"(<!doctype html>
<html><head><style>
  #a { border-left-style: solid; border-left-width: 2px; border-left-color: red }
  #b { border-top-style: solid }
  #c { border-right-width: 4px }
  #d { border-bottom-style: solid; border-bottom-width: -1px }
  #e { border: 1px solid blue; border-right-color: lime; border-right-width: thick }
</style></head>
<body><p id="a">a</p><p id="b">b</p><p id="c">c</p><p id="d">d</p><p id="e">e</p></body></html>)"));
    g_styles = css::resolve_styles(*g_document);
    {
        css::ComputedStyle const& a = style_of("a");
        CHECK(a.border_left.style == css::BorderStyle::Solid);
        CHECK(close(a.border_left.width, 2));
        CHECK(a.border_left.color == Color::rgb(255, 0, 0));
        CHECK(close(a.border_top.width, 0)); // the other sides untouched
        CHECK(close(style_of("b").border_top.width, 3)); // a style alone is medium wide
        CHECK(close(style_of("c").border_right.width, 0)); // a width with no style has no used width
        CHECK(close(style_of("d").border_bottom.width, 3)); // a negative width is ignored: medium stands
        css::ComputedStyle const& e = style_of("e");
        CHECK(close(e.border_right.width, 5));
        CHECK(e.border_right.color == Color::rgb(0, 255, 0));
        CHECK(e.border_left.color == Color::rgb(0, 0, 255));
        CHECK(close(e.border_left.width, 1));
    }

    // --- The font shorthand ---------------------------------------------------
    g_document = html::parse_document(std::string_view(R"(<!doctype html>
<html><head><style>
  body { font: 20px serif }
  #full { font: italic bold 12px/1.5 Verdana, sans-serif }
  #ratio { font: 10px/1 Verdana }
  #weight { font: 300 2em "Segoe UI" }
  #bad { font: bold }
  #system { font: menu }
</style></head>
<body><p id="base">a</p><p id="full">b</p><p id="ratio">c</p><p id="weight">d</p><p id="bad">e</p><p id="system">f</p></body></html>)"));
    g_styles = css::resolve_styles(*g_document);
    {
        CHECK(close(style_of("base").font_size, 20));
        css::ComputedStyle const& full = style_of("full");
        CHECK(close(full.font_size, 12));
        CHECK_EQ(full.font_weight, 700);
        CHECK(full.font_style == css::FontStyle::Italic);
        CHECK(close(full.line_height_px(), 18)); // 1.5 x 12
        CHECK(full.font_family && full.font_family->size() == 2 && (*full.font_family)[0] == "Verdana");
        css::ComputedStyle const& ratio = style_of("ratio");
        CHECK(close(ratio.font_size, 10));
        CHECK(close(ratio.line_height_px(), 10));
        CHECK_EQ(ratio.font_weight, 400); // the shorthand resets what it does not name
        css::ComputedStyle const& weight = style_of("weight");
        CHECK_EQ(weight.font_weight, 300);
        CHECK(close(weight.font_size, 40)); // 2em of the body's 20
        CHECK(close(style_of("bad").font_size, 20)); // no size and no family: not a shorthand
        CHECK_EQ(style_of("bad").font_weight, 400);
        CHECK(close(style_of("system").font_size, 20)); // the system fonts are not written
    }

    // --- ex and ch: the face's own measurements --------------------------------
    {
        // With the machine's fonts out of the way every family answers with
        // the built-in face, whose x-height is 15 of its 32 units per em and
        // whose every glyph advances 20 of them. So one ex is 15/32 of the
        // font size and one ch is 20/32 — neither the half both units used to
        // stand for.
        text::FontManager::instance().set_system_fonts(false);
        g_document = html::parse_document(std::string_view(R"(
<!doctype html>
<html><head><style>
  #plain { width: 10ex; height: 10ch; font-size: 32px }
  #sized { width: 2ex; font-size: 1ex }
  #late { width: 10ch; font-size: 32px }
  #calc { width: calc(10ch + 2px); font-size: 32px }
</style></head><body>
  <div id="plain"></div>
  <div id="sized"></div>
  <div id="late" style="font-family: monospace"></div>
  <div id="calc"></div>
</body></html>)"));
        g_styles = css::resolve_styles(*g_document);
        ComputedStyle const& plain = style_of("plain");
        CHECK(close(plain.width.value, 150)); // 10ex of 32px: 10 x 15/32 x 32
        CHECK(close(plain.height.value, 200)); // 10ch of 32px: 10 x 20/32 x 32
        // On font-size itself the unit resolves against the parent's font, so
        // 1ex of the initial 16px settles the size and the width follows it.
        ComputedStyle const& sized = style_of("sized");
        CHECK(close(sized.font_size, 7.5)); // 15/32 of 16
        CHECK(close(sized.width.value, 7.03125)); // 2ex of 7.5
        // The family is settled before the lengths are, whatever order the
        // cascade met them in: the style attribute here is applied after the
        // rule asking for 10ch, and the length still measures the face the
        // attribute names.
        CHECK(close(style_of("late").width.value, 200));
        ComputedStyle const& calc = style_of("calc");
        CHECK(calc.width.kind == LengthPercent::Kind::Px && close(calc.width.value, 202));
    }

    // --- The spacing properties ------------------------------------------------
    {
        g_document = html::parse_document(std::string_view(R"(
<!doctype html>
<html><head><style>
  body { font-size: 20px }
  #spaced { letter-spacing: 3px; word-spacing: 0.5em; text-indent: 2em }
  #normal { letter-spacing: normal; word-spacing: normal }
  #percent { text-indent: 25% }
  #negative { letter-spacing: -1px; text-indent: -3px }
  #bad { letter-spacing: 10%; word-spacing: 4; text-indent: 2em hanging }
  #wide { letter-spacing: inherit; text-indent: initial }
</style></head><body>
  <div id="spaced"><div id="wide">w</div></div>
  <div id="normal">n</div>
  <div id="percent">p</div>
  <div id="negative">m</div>
  <div id="bad">b</div>
</body></html>)"));
        g_styles = css::resolve_styles(*g_document);
        ComputedStyle const& spaced = style_of("spaced");
        CHECK(close(spaced.letter_spacing, 3));
        CHECK(close(spaced.word_spacing, 10)); // 0.5em of 20px
        CHECK(spaced.text_indent.kind == LengthPercent::Kind::Px && close(spaced.text_indent.value, 40));
        ComputedStyle const& normal = style_of("normal");
        CHECK(close(normal.letter_spacing, 0) && close(normal.word_spacing, 0));
        ComputedStyle const& percent = style_of("percent");
        CHECK(percent.text_indent.kind == LengthPercent::Kind::Percent
            && close(percent.text_indent.value, 25));
        ComputedStyle const& negative = style_of("negative");
        CHECK(close(negative.letter_spacing, -1)); // both take a negative length
        CHECK(close(negative.text_indent.value, -3));
        // A percentage on letter-spacing, a bare number on word-spacing and a
        // keyword beside the indent are all dropped, and the initial values
        // stand: the body declares none of the three.
        ComputedStyle const& bad = style_of("bad");
        CHECK(close(bad.letter_spacing, 0) && close(bad.word_spacing, 0));
        CHECK(close(bad.text_indent.value, 0));
        // All three inherit, and the CSS-wide keywords reach them.
        ComputedStyle const& wide = style_of("wide");
        CHECK(close(wide.letter_spacing, 3) && close(wide.word_spacing, 10));
        CHECK(close(wide.text_indent.value, 0)); // initial, not the parent's 40
    }

    // --- Counters -------------------------------------------------------------
    {
        // The three properties as written: a name alone takes the property's
        // own default (one for increment, nothing for the other two), a name
        // and an integer take the integer, and several pairs are a list. A
        // stray value drops the whole declaration.
        g_document = html::parse_document(std::string_view(R"(
<!doctype html>
<html><head><style>
  #pairs { counter-reset: a 5 b c -3 }
  #bare { counter-increment: a }
  #set { counter-set: a 7 }
  #none { counter-reset: none }
  #bad { counter-reset: a 2.5 }
  #reserved { counter-increment: initial }
</style></head><body>
  <div id="pairs"></div><div id="bare"></div><div id="set"></div>
  <div id="none"></div><div id="bad"></div><div id="reserved"></div>
</body></html>)"));
        g_styles = css::resolve_styles(*g_document);
        auto const op_is = [](css::CounterOps const& ops, std::size_t index,
                               std::string_view name, int value) {
            return index < ops.size() && ops[index].name == name && ops[index].value == value;
        };
        ComputedStyle const& pairs = style_of("pairs");
        if (CHECK(pairs.counter_reset && pairs.counter_reset->size() == 3)) {
            CHECK(op_is(*pairs.counter_reset, 0, "a", 5));
            CHECK(op_is(*pairs.counter_reset, 1, "b", 0)); // reset's default
            CHECK(op_is(*pairs.counter_reset, 2, "c", -3));
        }
        ComputedStyle const& bare = style_of("bare");
        if (CHECK(bare.counter_increment && bare.counter_increment->size() == 1))
            CHECK(op_is(*bare.counter_increment, 0, "a", 1)); // increment's default
        ComputedStyle const& set = style_of("set");
        if (CHECK(set.counter_set && set.counter_set->size() == 1))
            CHECK(op_is(*set.counter_set, 0, "a", 7));
        // `none` is an empty list, which is not the same as the property
        // never having been written (a null list).
        if (CHECK(style_of("none").counter_reset))
            CHECK(style_of("none").counter_reset->empty());
        CHECK(!style_of("bad").counter_reset); // a fraction is not an integer
        CHECK(!style_of("reserved").counter_increment); // a CSS-wide keyword is not a name
    }
    {
        // Scope, the way CSS 2.1 §12.4.3 draws it. The middle box resets the
        // counter its two siblings increment, and its instance covers the
        // sibling after it — so the three read 5, 10 and 15. The fourth asks
        // for a counter nothing ever reset, which reads as a zero.
        g_document = html::parse_document(std::string_view(R"(
<!doctype html>
<html><head><style>
  div { counter-increment: test 5 }
  #middle { counter-reset: test 5 }
  div::before { content: counter(test) }
  #orphan::before { content: counter(nobody) }
  #hidden { display: none; counter-increment: test 100 }
  #inside { counter-increment: test 100 }
</style></head><body>
  <div id="first"></div>
  <div id="middle"></div>
  <div id="last"></div>
  <div id="orphan"></div>
  <div id="hidden"><div id="inside"></div></div>
  <div id="after-hidden"></div>
</body></html>)"));
        g_styles = css::resolve_styles(*g_document);
        auto const before_text = [](std::string_view id) -> std::string {
            ComputedStyle const& style = style_of(id);
            if (!style.generated || !style.generated->before)
                return "<none>";
            return style.generated->before->text;
        };
        CHECK(before_text("first") == "5"); // the implicit reset to zero, then +5
        CHECK(before_text("middle") == "10"); // its own reset to 5, then +5
        CHECK(before_text("last") == "15"); // the middle box's instance is still in scope
        CHECK(before_text("orphan") == "0"); // a counter nobody reset reads zero
        // display: none does no counter work, and neither does anything
        // inside it — so the last box is 20 (the orphan incremented too)
        // plus 5, and not 20 + 5 + 100 + 100.
        CHECK(before_text("after-hidden") == "25");
    }
    {
        // Self-nesting: each list resets the counter again, so counters()
        // spells one value per level and counter() only the innermost. The
        // separator goes between the values, never at an end.
        g_document = html::parse_document(std::string_view(R"(
<!doctype html>
<html><head><style>
  ul { counter-reset: item }
  li { counter-increment: item }
  li::before { content: counters(item, ".") }
  li::after { content: counter(item) }
</style></head><body>
  <ul><li id="one"></li><li id="two"><ul><li id="deep"></li></ul></li></ul>
</body></html>)"));
        g_styles = css::resolve_styles(*g_document);
        auto const text = [](std::string_view id, bool after) -> std::string {
            ComputedStyle const& style = style_of(id);
            if (!style.generated)
                return "<none>";
            auto const& box = after ? style.generated->after : style.generated->before;
            return box ? box->text : std::string("<none>");
        };
        CHECK(text("one", false) == "1");
        CHECK(text("two", false) == "2");
        CHECK(text("deep", false) == "2.1"); // the outer list's 2, then the inner list's 1
        CHECK(text("deep", true) == "1"); // counter() takes the innermost alone
    }
    {
        // The predefined counter styles (css-counter-styles-3 §6, §7), at
        // the values that show what each does — and outside the range one
        // can write, its fallback's writing of the value.
        using css::ListStyleType;
        auto const in = [](std::string_view name, long long value) {
            return css::format_counter(value, ListStyleType::named(std::string(name), css::predefined_counter_style(name)));
        };
        CHECK(in("decimal", -12) == "-12");
        CHECK(in("decimal-leading-zero", 5) == "05");
        CHECK(in("decimal-leading-zero", -9) == "-9"); // the sign is one of the two characters
        CHECK(in("decimal-leading-zero", 100) == "100");
        CHECK(in("lower-roman", 1994) == "mcmxciv");
        CHECK(in("upper-roman", 1994) == "MCMXCIV");
        CHECK(in("upper-roman", 4000) == "4000"); // past what roman writes
        CHECK(in("lower-roman", 0) == "0");
        CHECK(in("lower-alpha", 1) == "a");
        CHECK(in("lower-alpha", 26) == "z");
        CHECK(in("lower-alpha", 27) == "aa"); // bijective: no zero digit
        CHECK(in("upper-latin", 28) == "AB");
        CHECK(in("upper-alpha", 0) == "0");
        CHECK(in("lower-greek", 1) == "α");
        CHECK(in("lower-greek", 18) == "σ"); // final sigma is not in the list
        CHECK(in("lower-greek", 24) == "ω");
        CHECK(in("armenian", 1) == "Ա");
        CHECK(in("upper-armenian", 1988) == "ՌՋՁԸ"); // 1000+900+80+8
        CHECK(in("lower-armenian", 1988) == "ռջձը");
        CHECK(in("armenian", 10000) == "10000"); // past its largest numeral
        CHECK(in("georgian", 1) == "ა");
        CHECK(in("georgian", 1988) == "ჩშპჱ");
        CHECK(in("georgian", 20000) == "20000");
        CHECK(in("arabic-indic", 2026) == "٢٠٢٦");
        CHECK(in("persian", 907) == "۹۰۷");
        CHECK(in("devanagari", -45) == "-४५");
        CHECK(in("thai", 10) == "๑๐");
        CHECK(in("cjk-decimal", 105) == "一〇五");
        CHECK(in("cjk-decimal", -1) == "-1"); // its range starts at zero
        CHECK(in("hiragana", 1) == "あ");
        CHECK(in("hiragana", 49) == "ああ"); // forty-eight letters
        CHECK(in("katakana-iroha", 2) == "ロ");
        CHECK(in("cjk-earthly-branch", 12) == "亥");
        CHECK(in("cjk-earthly-branch", 13) == "一三"); // a fixed style's fallback
        CHECK(in("cjk-heavenly-stem", 1) == "甲");
        CHECK(in("hebrew", 15) == "טו"); // nine and six, not ten and five
        CHECK(in("hebrew", 16) == "טז");
        CHECK(in("hebrew", 9999) == "ט׳תתקצט");
        CHECK(in("hebrew", 999999) == "תתקצט׳תתקצט"); // the thousands a numeral of their own
        CHECK(in("hebrew", 1000000) == "1000000");
        CHECK(in("ethiopic-numeric", 1) == "፩");
        CHECK(in("ethiopic-numeric", 100) == "፻");
        CHECK(in("ethiopic-numeric", 78010092) == "፸፰፻፩፼፺፪");
        CHECK(in("ethiopic-numeric", 780100000092ll) == "፸፰፻፩፼፼፺፪");
        CHECK(in("ethiopic-numeric", 0) == "0");
        // The longhand East Asian styles, in groups of four digits.
        CHECK(in("simp-chinese-informal", 0) == "零");
        CHECK(in("simp-chinese-informal", 10) == "十"); // ten to nineteen drop the one
        CHECK(in("simp-chinese-informal", 11) == "十一");
        CHECK(in("simp-chinese-informal", 110) == "一百一十");
        CHECK(in("simp-chinese-informal", 6001) == "六千零一"); // a run of zeros is one zero
        CHECK(in("simp-chinese-informal", 10010) == "一万零十");
        CHECK(in("simp-chinese-informal", 11000) == "一万一千"); // the zeros that end a group are not said
        CHECK(in("simp-chinese-informal", 100000001) == "一亿零一");
        CHECK(in("simp-chinese-informal", 1001001001001ll) == "一万亿零十亿零一百万一千零一");
        CHECK(in("simp-chinese-informal", -1) == "负一");
        CHECK(in("simp-chinese-formal", 10) == "壹拾");
        CHECK(in("simp-chinese-formal", 12345) == "壹万贰仟叁佰肆拾伍");
        CHECK(in("trad-chinese-informal", 99999) == "九萬九千九百九十九");
        CHECK(in("trad-chinese-formal", 1234567890123ll) == "壹兆貳仟參佰肆拾伍億陸仟柒佰捌拾玖萬零壹佰貳拾參");
        CHECK(in("cjk-ideographic", 21) == "二十一");
        CHECK(in("trad-chinese-informal", 10000000000000000ll) == "一〇〇〇〇〇〇〇〇〇〇〇〇〇〇〇〇"); // past sixteen digits: cjk-decimal
        CHECK(in("japanese-informal", 1000) == "千"); // no one before a place
        CHECK(in("japanese-informal", 10000) == "一万"); // but before a group
        CHECK(in("japanese-informal", 11000) == "一万千");
        CHECK(in("japanese-informal", 1010101010101ll) == "一兆百一億百一万百一");
        CHECK(in("japanese-informal", -10000) == "マイナス一万");
        CHECK(in("japanese-formal", 12345) == "壱萬弐阡参百四拾伍");
        CHECK(in("japanese-formal", 0) == "零");
        CHECK(in("korean-hangul-formal", 12345) == "일만 이천삼백사십오"); // a space between groups
        CHECK(in("korean-hangul-formal", -1) == "마이너스 일");
        CHECK(in("korean-hanja-informal", 10000) == "萬"); // ten thousand alone says no one
        CHECK(in("korean-hanja-informal", 100010000) == "一億 萬");
        CHECK(in("korean-hanja-informal", 20000) == "二萬");
        CHECK(in("korean-hanja-formal", 1001001001001ll) == "壹兆 壹拾億 壹百萬 壹仟壹");
        CHECK(css::format_counter(7, ListStyleType::none()).empty());
        CHECK(css::format_counter(7, ListStyleType()) == "•"); // a sign says nothing of the number
        // A marker is the value between the style's prefix and suffix.
        CHECK(css::marker_string(3, ListStyleType::decimal()) == "3. ");
        CHECK(css::marker_string(3, ListStyleType()) == "• ");
        CHECK(css::marker_string(3, ListStyleType::named("hiragana", css::predefined_counter_style("hiragana"))) == "う、");
        CHECK(css::marker_string(3, ListStyleType::named("korean-hanja-formal", css::predefined_counter_style("korean-hanja-formal"))) == "參, ");
        CHECK(css::marker_string(3, ListStyleType::named("ethiopic-numeric", css::predefined_counter_style("ethiopic-numeric"))) == "፫/ ");
        CHECK(css::marker_string(3, ListStyleType::string("-> ")) == "-> ");
        CHECK(css::marker_string(3, ListStyleType::named("nothing-defines-this", nullptr)) == "3. "); // an unknown name: decimal
        // A disclosure sign points along the line when closed, across it when open.
        css::CounterFlow rtl;
        rtl.rtl = true;
        css::CounterFlow down;
        down.lines = css::CounterFlow::Lines::VerticalRl;
        CHECK(in("disclosure-closed", 1) == "▸");
        CHECK(css::format_counter(1, ListStyleType::named("disclosure-closed", css::predefined_counter_style("disclosure-closed")), rtl) == "◂");
        CHECK(css::format_counter(1, ListStyleType::named("disclosure-closed", css::predefined_counter_style("disclosure-closed")), down) == "▾");
        CHECK(css::format_counter(1, ListStyleType::named("disclosure-open", css::predefined_counter_style("disclosure-open")), down) == "◂");
        CHECK(in("disclosure-open", 1) == "▾");
    }
    {
        // @counter-style (css-counter-styles-3 §3): each system, the
        // descriptors, extending, falling back, and the rules that are not
        // rules.
        g_document = html::parse_document(std::string_view(R"HTML(
<!doctype html>
<html><head><style>
  @counter-style cyc { system: cyclic; symbols: A B C; suffix: ") " }
  @counter-style fix { system: fixed 5; symbols: X Y; }
  @counter-style sym { system: symbolic; symbols: "*" "+"; }
  @counter-style alp { system: alphabetic; symbols: a b; }
  @counter-style num { system: numeric; symbols: "0" "1"; negative: "(" ")"; pad: 4 "_"; prefix: "<" }
  @counter-style add { system: additive; additive-symbols: 5 V, 1 I, 0 N; range: 0 7; fallback: cyc }
  @counter-style ext { system: extends num; pad: 0 ""; suffix: ">" }
  @counter-style lower-roman { system: extends upper-alpha }
  @counter-style ring-a { system: extends ring-b; prefix: "a" }
  @counter-style ring-b { system: extends ring-a; prefix: "b" }
  @counter-style loop-a { system: fixed; symbols: Q; fallback: loop-b }
  @counter-style loop-b { system: fixed; symbols: R; fallback: loop-a }
  @counter-style decimal { system: cyclic; symbols: Z }
  @counter-style none { system: cyclic; symbols: Z }
  @counter-style short { system: alphabetic; symbols: only }
  @counter-style mixed { system: extends decimal; symbols: Z }
  @counter-style twice { system: cyclic; symbols: first }
  @counter-style twice { system: cyclic; symbols: second }
  @counter-style twice { system: alphabetic; symbols: broken }
  @counter-style calc { system: fixed calc(1 + 2); symbols: T; pad: calc(1 + 1) "p" }
  div { counter-reset: n 0 }
  div::before { content: counter(n, cyc) "|" counter(n, fix) "|" counter(n, sym) "|" counter(n, alp) "|" counter(n, num)
    "|" counter(n, add) "|" counter(n, ext) "|" counter(n, lower-roman) "|" counter(n, ring-a) "|" counter(n, loop-a)
    "|" counter(n, decimal) "|" counter(n, short) "|" counter(n, mixed) "|" counter(n, twice) "|" counter(n, calc)
    "|" counter(n, symbols(cyclic "x" "y")) "|" counter(n, symbols(numeric "o" "i")) "|" counter(n, none) }
  #zero { counter-set: n 0 } #one { counter-set: n 1 } #three { counter-set: n 3 } #six { counter-set: n 6 } #eight { counter-set: n 8 }
  #minus { counter-set: n -3 }
  ol { list-style-type: cyc }
  #string { list-style-type: "> " }
  #anonymous { list-style-type: symbols(fixed "α" "β") }
  #shorthand { list-style: inside ext }
  #shorthand-none { list-style: none }
  #shorthand-image { list-style: url(dot.png) none sym }
  #unknown { list-style-type: no-such-style }
  #cased { list-style-type: Lower-Greek }
</style></head><body>
  <div id="zero"></div><div id="one"></div><div id="three"></div><div id="six"></div><div id="eight"></div><div id="minus"></div>
  <ol id="list"><li id="item">x</li></ol><ul id="string"></ul><ul id="anonymous"></ul><ul id="shorthand"></ul>
  <ul id="shorthand-none"></ul><ul id="shorthand-image"></ul><ul id="unknown"></ul><ul id="cased"></ul>
</body></html>)HTML"));
        g_styles = css::resolve_styles(*g_document);
        auto const before_text = [](std::string_view id) -> std::string {
            ComputedStyle const& style = style_of(id);
            return style.generated && style.generated->before ? style.generated->before->text : std::string("<none>");
        };
        // cyc fix sym alp num add ext lower-roman ring-a loop-a decimal short mixed twice calc symbols symbols none
        CHECK(before_text("zero") == "C|0|0|0|___0|N|0|0|0|0|0|0|0|second|0|y|o|");
        CHECK(before_text("one") == "A|1|*|a|___1|I|1|A|1|Q|1|1|1|second|1|x|i|");
        CHECK(before_text("three") == "C|3|**|aa|__11|III|11|C|3|3|3|3|3|second|pT|x|ii|"); // calc: a fixed style from 3, padded to two
        CHECK(before_text("six") == "C|Y|+++|bb|_110|VI|110|F|6|6|6|6|6|second|6|y|iio|");
        CHECK(before_text("eight") == "B|8|++++|aab|1000|B|1000|H|8|8|8|8|8|second|8|y|iooo|"); // add: past its range, cyc writes it
        // Below one a symbolic or alphabetic style has nothing to write; the
        // signs of a negative number count toward the padding.
        CHECK(before_text("minus") == "C|-3|-3|-3|(11)|C|(11)|-3|-3|-3|-3|-3|-3|second|-3|x|-ii|");
        CHECK(css::marker_string(2, style_of("item").list_style_type) == "B) "); // inherited, with the style's suffix
        CHECK(style_of("list").list_style_type.css_text() == "cyc");
        CHECK(css::marker_string(2, style_of("string").list_style_type) == "> ");
        CHECK(style_of("string").list_style_type.css_text() == "\"> \"");
        CHECK(css::marker_string(2, style_of("anonymous").list_style_type) == "β ");
        CHECK(css::marker_string(3, style_of("anonymous").list_style_type) == "3 "); // decimal past a fixed style's symbols, its own suffix
        CHECK(style_of("anonymous").list_style_type.css_text() == "symbols(fixed \"α\" \"β\")");
        CHECK(css::marker_string(2, style_of("shorthand").list_style_type) == "<10>");
        CHECK(style_of("shorthand").list_style_position == css::ListStylePosition::Inside);
        CHECK(style_of("shorthand-none").list_style_type.is_none());
        CHECK(css::marker_string(2, style_of("shorthand-image").list_style_type) == "+. "); // the none is the image's
        CHECK(style_of("unknown").list_style_type.css_text() == "no-such-style");
        CHECK(css::marker_string(2, style_of("unknown").list_style_type) == "2. ");
        CHECK(style_of("cased").list_style_type.css_text() == "lower-greek"); // a predefined name in any case
        CHECK(style_of("cased").list_style_type == css::ListStyleType::named("lower-greek", css::predefined_counter_style("lower-greek")));
    }
    {
        // counter()'s second argument is a counter style, counters()' third;
        // a counters() written without its separator drops the declaration.
        g_document = html::parse_document(std::string_view(R"(
<!doctype html>
<html><head><style>
  div { counter-reset: n 4 }
  #styled::before { content: counter(n, upper-roman) }
  #latin::before { content: counter(n, lower-latin) }
  #nested::before { content: counters(n, "-", decimal-leading-zero) }
  #unknown::before { content: counter(n, cjk-ideographic) }
  #noseparator::before { content: counters(n) }
</style></head><body>
  <div id="styled"></div><div id="latin"></div><div id="nested"></div>
  <div id="unknown"></div><div id="noseparator"></div>
</body></html>)"));
        g_styles = css::resolve_styles(*g_document);
        auto const before_text = [](std::string_view id) -> std::string {
            ComputedStyle const& style = style_of(id);
            if (!style.generated || !style.generated->before)
                return "<none>";
            return style.generated->before->text;
        };
        CHECK(before_text("styled") == "IV");
        CHECK(before_text("latin") == "d"); // lower-latin is the lower-alpha list
        CHECK(before_text("nested") == "04");
        CHECK(before_text("unknown") == "四"); // the Chinese longhand, by its older name
        CHECK(before_text("noseparator") == "<none>"); // counters() must be told its separator
    }

    // --- ::marker (css-lists-3 §3.1): a list item's marker has a style of its
    // own, of the properties that apply to it, and its content may write it ----
    {
        g_document = html::parse_document(std::string_view(R"HTML(<!doctype html>
<html><head><style>
  li { color: black }
  #plain::marker { color: rgb(0, 128, 0); font-weight: bold; width: 300px; background-color: red }
  #written::marker { content: "(" counter(list-item, upper-roman) ")" }
  #gone::marker { content: none }
  p::marker { color: red }
</style></head><body>
  <ol><li id="unstyled">a</li><li id="plain">b</li><li id="written">c</li><li id="gone">d</li></ol><p id="noitem">e</p>
</body></html>)HTML"));
        g_styles = css::resolve_styles(*g_document);
        CHECK(!style_of("unstyled").generated);
        CHECK(style_of("plain").generated && style_of("plain").generated->marker);
        if (style_of("plain").generated && style_of("plain").generated->marker) {
            css::ComputedStyle const& marker = style_of("plain").generated->marker->style;
            CHECK(marker.color == Color::rgb(0, 128, 0));
            CHECK(marker.font_weight == 700);
            CHECK(marker.width.is_auto()); // not a property of a marker
            CHECK(marker.background_color.a == 0);
            CHECK(marker.content.kind == css::Content::Kind::Normal); // the list style writes it
        }
        CHECK(style_of("written").generated && style_of("written").generated->marker
            && style_of("written").generated->marker->text == "(III)");
        CHECK(style_of("gone").generated && style_of("gone").generated->marker
            && style_of("gone").generated->marker->style.content.kind == css::Content::Kind::None);
        CHECK(!style_of("noitem").generated); // only a list item has a marker
    }

    // --- Flow-relative properties ---------------------------------------------
    {
        g_document = html::parse_document(std::string_view(R"(
<!doctype html>
<html><head><style>
  #a { padding-inline-start: 30px; padding-inline-end: 40px }
  #b { padding-inline: 10px 40px }
  #c { padding-inline: 7px }
  #d { margin-block: 20px 30px; margin-inline-start: 25px }
  #e { border-inline-start: 6px solid red; border-block-end: 3px solid }
  #f { inline-size: 120px; block-size: 40px; max-inline-size: 90px; min-block-size: 5px }
  #g { border-inline-width: 4px 8px; border-inline-style: solid; border-block-style: dashed }
  #h { inset-inline-start: 15px; inset-block-end: 45px }
  #i { margin-inline-start: 25px; margin-left: 5px }
  #j { margin-left: 5px; margin-inline-start: 25px }
  #k { padding-inline-start: 30px; direction: rtl }
  #l { margin-inline: 1px 2px 3px }
  #m { margin-inline-start: 12px }
  #n { margin-inline-start: inherit }
  #o { border-inline: 5px solid }
  .rtl { direction: rtl }
</style></head><body>
  <div id="a"></div><div id="b"></div><div id="c"></div><div id="d"></div>
  <div id="e"></div><div id="f"></div><div id="g"></div><div id="h"></div>
  <div id="i"></div><div id="j"></div><div id="k"></div><div id="l"></div>
  <div id="o"></div>
  <div id="m"><div id="n"></div></div>
  <div class="rtl">
    <div id="p" style="padding-inline-start: 30px"></div>
    <div id="q" style="margin-inline-end: 25px"></div>
    <div id="r" style="border-inline-start: 6px solid red"></div>
    <div id="s" style="inset-inline-start: 15px"></div>
  </div>
</body></html>)"));
        g_styles = css::resolve_styles(*g_document);
        // In a left-to-right element the inline start is the left.
        CHECK(close(style_of("a").padding_left.value, 30));
        CHECK(close(style_of("a").padding_right.value, 40));
        CHECK(close(style_of("b").padding_left.value, 10)); // the pair shorthand: start then end
        CHECK(close(style_of("b").padding_right.value, 40));
        CHECK(close(style_of("c").padding_left.value, 7)); // one value reaches both
        CHECK(close(style_of("c").padding_right.value, 7));
        // The block axis is the vertical one whichever way the text reads.
        CHECK(close(style_of("d").margin_top.value, 20));
        CHECK(close(style_of("d").margin_bottom.value, 30));
        CHECK(close(style_of("d").margin_left.value, 25));
        CHECK(close(style_of("e").border_left.width, 6));
        CHECK(style_of("e").border_left.style == css::BorderStyle::Solid);
        CHECK(close(style_of("e").border_bottom.width, 3)); // a width needs a style to be a width
        CHECK(close(style_of("f").width.value, 120)); // inline-size is the width here
        CHECK(close(style_of("f").height.value, 40));
        CHECK(close(style_of("f").max_width.value, 90));
        CHECK(close(style_of("f").min_height.value, 5));
        CHECK(close(style_of("g").border_left.width, 4));
        CHECK(close(style_of("g").border_right.width, 8));
        CHECK(style_of("g").border_top.style == css::BorderStyle::Dashed);
        CHECK(close(style_of("h").left.value, 15));
        CHECK(close(style_of("h").bottom.value, 45));
        CHECK(close(style_of("o").border_left.width, 5)); // one border, both inline edges
        CHECK(close(style_of("o").border_right.width, 5));
        // The mapping happens in cascade order, so the one written later wins
        // whichever of the two names it was written under.
        CHECK(close(style_of("i").margin_left.value, 5));
        CHECK(close(style_of("j").margin_left.value, 25));
        // The direction that decides the mapping is the element's own, even
        // when it is set on the very element the property is on.
        CHECK(close(style_of("k").padding_right.value, 30));
        CHECK(close(style_of("k").padding_left.value, 0));
        // A pair shorthand takes at most one value per edge.
        CHECK(close(style_of("l").margin_left.value, 0));
        CHECK(close(style_of("l").margin_right.value, 0));
        // inherit on a flow-relative property reaches the physical one it
        // stands for, in the parent as well as the child.
        CHECK(close(style_of("n").margin_left.value, 12));
        // And in a right-to-left element the inline start is the right.
        CHECK(close(style_of("p").padding_right.value, 30));
        CHECK(close(style_of("q").margin_left.value, 25));
        CHECK(close(style_of("r").border_right.width, 6));
        CHECK(close(style_of("s").right.value, 15));
    }

    // --- @supports -----------------------------------------------------------
    {
        g_document = html::parse_document(std::string_view(R"(
<!doctype html>
<html><head><style>
  @supports (display: block) { #known { color: red } }
  @supports (totally-not-a-real-property: 42) { #unknown-prop { color: red } }
  @supports (display: not-a-real-keyword-xyz) { #bad-value { color: red } }
  @supports (display: block) and (color: red) { #and-true { color: red } }
  @supports (display: block) and (totally-not-a-real-property: 1) { #and-false { color: red } }
  @supports (display: block) or (totally-not-a-real-property: 1) { #or-true { color: red } }
  @supports not (totally-not-a-real-property: 1) { #not-true { color: red } }
  @media (min-width: 1px) { @supports (display: block) { #nested-in-media { color: red } } }
  @supports (display: block) { @media (min-width: 1px) { #media-in-supports { color: red } } }
  @supports selector(div > span) { #selector-ok { color: red } }
  @supports selector(:not-a-real-pseudo-xyz) { #selector-bad { color: red } }
  @supports (--any-custom-prop: this is not even a real value !!) { #custom-prop { color: red } }
</style></head><body>
  <div id="known"></div><div id="unknown-prop"></div><div id="bad-value"></div>
  <div id="and-true"></div><div id="and-false"></div><div id="or-true"></div>
  <div id="not-true"></div><div id="nested-in-media"></div><div id="media-in-supports"></div>
  <div><span></span></div><div id="selector-ok"></div><div id="selector-bad"></div>
  <div id="custom-prop"></div>
</body></html>)"));
        g_styles = css::resolve_styles(*g_document);
        auto const is_red = [](std::string_view id) { return style_of(id).color == Color::rgb(255, 0, 0); };
        CHECK(is_red("known"));
        CHECK(!is_red("unknown-prop"));
        CHECK(!is_red("bad-value"));
        CHECK(is_red("and-true"));
        CHECK(!is_red("and-false"));
        CHECK(is_red("or-true"));
        CHECK(is_red("not-true"));
        CHECK(is_red("nested-in-media"));
        CHECK(is_red("media-in-supports"));
        CHECK(is_red("selector-ok"));
        CHECK(!is_red("selector-bad"));
        CHECK(is_red("custom-prop"));
    }

    // --- font-synthesis: what may be faked, inherited; oblique apart --------
    {
        g_document = html::parse_document(std::string_view(R"(
<!doctype html>
<html><head><style>
  #plain { font-weight: bold; font-style: italic }
  #none { font-synthesis: none; font-weight: bold; font-style: italic }
  #none > span { font-synthesis-weight: auto }
  #some { font-synthesis: style weight; font-style: oblique }
  #oblique-only { font-synthesis-style: oblique-only; font-style: italic }
  #oblique-only > span { font-style: oblique }
  #bad { font-synthesis: none weight; font-synthesis-weight: normal; font-synthesis-style: none oblique-only }
  @supports (font-synthesis-weight: auto) and (font-synthesis: weight oblique-only position) {
    #supported { color: red }
  }
</style></head><body>
  <div id="plain"></div><div id="none"><span id="none-child"></span></div><div id="some"></div>
  <div id="oblique-only"><span id="oblique-child"></span></div><div id="bad"></div><div id="supported"></div>
</body></html>)"));
        g_styles = css::resolve_styles(*g_document);
        ComputedStyle const& plain = style_of("plain");
        CHECK(plain.drawn_bold(false) && plain.drawn_slant(false));
        ComputedStyle const& none = style_of("none");
        CHECK(!none.font_synthesis_weight && none.font_synthesis_style == css::FontSynthesisStyle::None);
        CHECK(!none.font_synthesis_small_caps && !none.font_synthesis_position);
        CHECK(none.bold() && none.slanted() && !none.drawn_bold(false) && !none.drawn_slant(false));
        CHECK(none.drawn_bold(true) && none.drawn_slant(true)); // a face with the style designed in keeps it
        ComputedStyle const& none_child = style_of("none-child"); // inherits, then allows bold again
        CHECK(none_child.drawn_bold(false) && !none_child.drawn_slant(false));
        ComputedStyle const& some = style_of("some");
        CHECK(some.font_style == css::FontStyle::Oblique && some.drawn_slant(false));
        CHECK(some.font_synthesis_weight && !some.font_synthesis_small_caps && !some.font_synthesis_position);
        CHECK(!style_of("oblique-only").drawn_slant(false)); // italic may not be faked
        CHECK(style_of("oblique-child").drawn_slant(false)); // oblique may
        ComputedStyle const& bad = style_of("bad"); // every one invalid: the initial values stand
        CHECK(bad.font_synthesis_weight && bad.font_synthesis_style == css::FontSynthesisStyle::Auto);
        CHECK(bad.font_synthesis_small_caps && bad.font_synthesis_position);
        CHECK(style_of("supported").color == Color::rgb(255, 0, 0));
    }

    // --- Custom properties: inheritance, the keywords, cycles, sharing ------------
    {
        g_document = html::parse_document(std::string_view(R"HTML(<!doctype html>
<html id="root"><head><style>
  :root { --a: rgb(1, 1, 1); --b: 3px; --c: rgb(2, 2, 2) }
  #mid { --mid: rgb(4, 4, 4) }
  #low { --low: 5px; color: var(--mid); padding-left: var(--b); background-color: var(--c) }
  #hide-a { --a: initial }
  #under-hide { --z: 6px; color: var(--a, rgb(16, 16, 16)) }
  #override { --a: rgb(7, 7, 7); color: var(--a) }
  #kw-initial { --a: initial; --uses-a: var(--a, rgb(8, 8, 8)); color: var(--uses-a) }
  #kw-inherit { --a: rgb(9, 9, 9) }
  #kw-inherit { --a: inherit; color: var(--a) }
  #kw-unset { --b: 1px; --b: unset; padding-left: var(--b) }
  #cycle { --p: var(--q); --q: var(--p); --r: var(--p, rgb(6, 6, 6)); --s: var(--s, 1px);
           color: var(--r); background-color: var(--p, rgb(3, 3, 3)); padding-left: var(--s, 2px) }
  #fallback { --f: var(--nope, rgb(12, 12, 12)); color: var(--f); padding-left: var(--nope, 11px) }
  #own-wins { --reads-a: var(--a); --a: rgb(13, 13, 13); color: var(--reads-a) }
  #sib1 { --sib: rgb(14, 14, 14); color: var(--sib) }
  #sib2 { color: var(--sib, rgb(15, 15, 15)) }
  #many { --m0: 0px; --m1: 1px; --m2: 2px; --m3: 3px; --m4: 4px; --m5: 5px; --m6: 6px; --m7: 7px;
          --m8: 8px; --m9: 9px; --m10: 10px; --m11: 11px; --m12: 12px; --m13: 13px; --m14: 14px;
          --m15: 15px; --m16: 16px; --m17: 17px; --m18: 18px; --m19: 19px }
  #many-child { --n: var(--m19); padding-left: var(--n) }
</style></head><body>
  <div id="top"><div id="mid"><div id="low"><span id="leaf">x</span></div>
    <div id="hide-a"><div id="under-hide">x</div></div></div></div>
  <div id="override">x</div><div id="kw-initial">x</div><div id="kw-inherit">x</div><div id="kw-unset">x</div>
  <div id="cycle">x</div><div id="fallback">x</div><div id="own-wins">x</div>
  <div id="sib1">x</div><div id="sib2">x</div>
  <div id="many"><div id="many-child">x</div></div>
</body></html>)HTML"));
        g_styles = css::resolve_styles(*g_document);
        auto const value_of = [](std::string_view id, std::string_view name) -> std::vector<css::ComponentValue> const* {
            ComputedStyle const& style = style_of(id);
            return style.custom ? style.custom->find(name) : nullptr;
        };

        // Three levels, the middle declaring one: the root's values and the
        // middle's reach the bottom, and an element that declares nothing
        // shares its parent's whole set.
        ComputedStyle const& root = style_of("root");
        ComputedStyle const& top = style_of("top");
        ComputedStyle const& low = style_of("low");
        CHECK(value_of("root", "--a") != nullptr);
        CHECK(value_of("mid", "--mid") != nullptr && value_of("top", "--mid") == nullptr);
        CHECK(low.color == Color::rgb(4, 4, 4));
        CHECK(close(low.padding_left.value, 3));
        CHECK(low.background_color == Color::rgb(2, 2, 2));
        CHECK(top.custom && top.custom == root.custom);
        CHECK(style_of("leaf").custom == low.custom);
        // The sharing itself: an inherited entry is the same object in every
        // set that holds it, whether the element declares or not.
        CHECK(value_of("mid", "--a") == value_of("root", "--a"));
        CHECK(value_of("low", "--a") == value_of("root", "--a"));
        CHECK(value_of("low", "--c") == value_of("root", "--c"));
        CHECK(value_of("low", "--mid") == value_of("mid", "--mid"));
        CHECK(value_of("leaf", "--low") == value_of("low", "--low"));
        // `initial` hides the inherited value from the element's descendants
        // too, even those that declare properties of their own.
        CHECK(value_of("hide-a", "--a") == nullptr);
        CHECK(value_of("under-hide", "--a") == nullptr);
        CHECK(value_of("under-hide", "--mid") == value_of("mid", "--mid"));
        CHECK(style_of("under-hide").color == Color::rgb(16, 16, 16));

        // An element's own value overrides the inherited one for it and its
        // descendants, and leaves the parent's alone.
        CHECK(style_of("override").color == Color::rgb(7, 7, 7));
        CHECK(value_of("override", "--a") != value_of("root", "--a"));
        CHECK(value_of("override", "--b") == value_of("root", "--b"));

        // `initial` is the guaranteed-invalid value even to the element's
        // other declarations; `inherit` and `unset` keep the inherited value,
        // the very object.
        CHECK(value_of("kw-initial", "--a") == nullptr);
        CHECK(style_of("kw-initial").color == Color::rgb(8, 8, 8));
        CHECK(style_of("kw-inherit").color == Color::rgb(1, 1, 1));
        CHECK(value_of("kw-inherit", "--a") == value_of("root", "--a"));
        CHECK(close(style_of("kw-unset").padding_left.value, 3));
        CHECK(value_of("kw-unset", "--b") == value_of("root", "--b"));

        // A cycle, and a property that refers to itself, hold the
        // guaranteed-invalid value; one that refers into the cycle takes its
        // fallback.
        ComputedStyle const& cycle = style_of("cycle");
        CHECK(value_of("cycle", "--p") == nullptr && value_of("cycle", "--q") == nullptr);
        CHECK(value_of("cycle", "--s") == nullptr);
        CHECK(value_of("cycle", "--r") != nullptr);
        CHECK(cycle.color == Color::rgb(6, 6, 6));
        CHECK(cycle.background_color == Color::rgb(3, 3, 3));
        CHECK(close(cycle.padding_left.value, 2));

        // A fallback stands for a name that has no value, in a custom
        // property and in any other.
        CHECK(style_of("fallback").color == Color::rgb(12, 12, 12));
        CHECK(close(style_of("fallback").padding_left.value, 11));

        // A value that reads a name the same element overrides reads the
        // element's own value, whatever order they were written in.
        CHECK(style_of("own-wins").color == Color::rgb(13, 13, 13));

        // Siblings do not see each other's declarations.
        CHECK(style_of("sib1").color == Color::rgb(14, 14, 14));
        CHECK(style_of("sib2").color == Color::rgb(15, 15, 15));
        CHECK(value_of("sib2", "--sib") == nullptr);

        // Declarations enough to rival the inherited set fold into one flat
        // set, still of the same shared objects.
        ComputedStyle const& many = style_of("many");
        CHECK(many.custom && !many.custom->base);
        CHECK(value_of("many", "--a") == value_of("root", "--a"));
        CHECK(value_of("many-child", "--m7") == value_of("many", "--m7"));
        CHECK(close(style_of("many-child").padding_left.value, 19));
    }

    // --- Text decorations (css-text-decor-4): the properties, and what a box
    // propagates to its in-flow descendants (§2.1) ---------------------------
    {
        g_document = html::parse_document(std::string_view(R"HTML(<!doctype html>
<html><head><style>
  body { font-size: 20px; color: rgb(1, 2, 3) }
  #all { text-decoration: underline overline wavy rgb(200, 0, 0) 3px }
  #reset { text-decoration: dotted rgb(9, 9, 9) 4px; text-decoration: line-through }
  #longhands { text-decoration-line: underline blink; text-decoration-style: double;
               text-decoration-color: rgb(0, 100, 0); text-decoration-thickness: from-font;
               text-underline-offset: 50%; text-underline-position: under left; text-decoration-skip-ink: none }
  #bad { text-decoration: underline underline; text-decoration-line: sideways; text-decoration-style: zigzag;
         text-underline-position: under from-font; text-decoration-skip-ink: some }
  #pct { text-decoration-thickness: 25%; text-underline-offset: calc(0.5em - 2px) }
  #link { text-decoration: underline; color: rgb(0, 0, 238) }
  #ib { display: inline-block; text-decoration: overline }
  #float { float: left }
  #abs { position: absolute }
  #contents { display: contents; text-decoration: line-through }
  #raised { vertical-align: super; text-decoration: underline }
</style></head><body>
  <p id="all">x</p><p id="reset">x</p><p id="longhands">x</p><p id="bad">x</p><p id="pct">x</p>
  <p><a id="link" href="#">a <span id="inner">b <b id="deeper">c</b></span>
    <span id="ib">d <i id="in-ib">e</i></span> <span id="float">f</span> <span id="abs">g</span></a></p>
  <div id="contents"><p id="through-contents">h</p></div>
  <p><span id="raised">i <em id="under-raised">j</em></span></p>
</body></html>)HTML"));
        g_styles = css::resolve_styles(*g_document);
        using namespace css;
        ComputedStyle const& all = style_of("all");
        CHECK(all.text_decoration_line == (DecorationLine::Underline | DecorationLine::Overline));
        CHECK(all.text_decoration_style == DecorationStyle::Wavy);
        CHECK(!all.text_decoration_current_color && all.text_decoration_color == Color::rgb(200, 0, 0));
        CHECK(all.text_decoration_thickness == (DecorationLength { DecorationLength::Kind::Length, 3 }));
        // The shorthand resets what it leaves out.
        ComputedStyle const& reset = style_of("reset");
        CHECK(reset.text_decoration_line == DecorationLine::LineThrough);
        CHECK(reset.text_decoration_style == DecorationStyle::Solid);
        CHECK(reset.text_decoration_current_color);
        CHECK(reset.text_decoration_thickness.kind == DecorationLength::Kind::Auto);
        ComputedStyle const& longhands = style_of("longhands");
        CHECK(longhands.text_decoration_line == (DecorationLine::Underline | DecorationLine::Blink));
        CHECK(longhands.text_decoration_style == DecorationStyle::Double);
        CHECK(longhands.text_decoration_color == Color::rgb(0, 100, 0));
        CHECK(longhands.text_decoration_thickness.kind == DecorationLength::Kind::FromFont);
        CHECK(longhands.text_underline_offset == (DecorationLength { DecorationLength::Kind::Percent, 50 }));
        CHECK(longhands.text_underline_position == (UnderlinePosition::Under | UnderlinePosition::Left));
        CHECK(longhands.text_decoration_skip_ink == SkipInk::None);
        // Declarations that do not parse whole change nothing.
        ComputedStyle const& bad = style_of("bad");
        CHECK(bad.text_decoration_line == 0);
        CHECK(bad.text_decoration_style == DecorationStyle::Solid);
        CHECK(bad.text_underline_position == 0);
        CHECK(bad.text_decoration_skip_ink == SkipInk::Auto);
        // A percentage stays one; a sum with a length is resolved at 1em.
        CHECK(style_of("pct").text_decoration_thickness == (DecorationLength { DecorationLength::Kind::Percent, 25 }));
        CHECK(style_of("pct").text_underline_offset == (DecorationLength { DecorationLength::Kind::Length, 8 }));
        // Offset, position and skip-ink inherit; the rest does not.
        CHECK(style_of("longhands").text_underline_offset.kind == DecorationLength::Kind::Percent);
        CHECK(style_of("inner").text_decoration_line == 0);
        // The link's underline reaches its in-flow descendants, in its own
        // color, and stops at an inline-block, a float and an abspos box.
        auto const handed = [](ComputedStyle const& style) { return style.decorations ? style.decorations->size() : 0u; };
        CHECK_EQ(handed(style_of("inner")), 1u);
        CHECK_EQ(handed(style_of("deeper")), 1u);
        if (CHECK(style_of("deeper").decorations)) {
            Decoration const& from_link = style_of("deeper").decorations->front();
            CHECK(from_link.lines == DecorationLine::Underline);
            CHECK(from_link.color == Color::rgb(0, 0, 238));
            CHECK(from_link.on_line_baseline); // an inline box, not raised: on the line's baseline
        }
        CHECK_EQ(handed(style_of("ib")), 0u);
        CHECK_EQ(handed(style_of("in-ib")), 1u); // the inline-block's own overline, not the link's underline
        CHECK(style_of("in-ib").decorations && style_of("in-ib").decorations->front().lines == DecorationLine::Overline);
        CHECK_EQ(handed(style_of("float")), 0u);
        CHECK_EQ(handed(style_of("abs")), 0u);
        // display: contents has no box: its own line reaches nothing.
        CHECK_EQ(handed(style_of("through-contents")), 0u);
        // A raised inline box draws its lines at its own baseline.
        CHECK(style_of("raised").raised_inline);
        CHECK(style_of("under-raised").raised_inline);
        if (CHECK(style_of("under-raised").decorations))
            CHECK(!style_of("under-raised").decorations->front().on_line_baseline);
    }

    // --- clip (CSS 2.1 §11.1.2): rect() with commas or without, auto sides ---
    {
        g_document = html::parse_document(std::string_view(R"HTML(<!doctype html>
<html><head><style>
  body { font-size: 10px }
  #commas { clip: rect(1px, 20px, 2em, auto) }
  #spaces { clip: rect(0 5px 6px 0) }
  #back { clip: rect(1px, 2px, 3px, 4px); clip: auto }
  #bad1 { clip: rect(1px, 2px, 3px) }
  #bad2 { clip: rect(1px, 2px 3px, 4px) }
  #bad3 { clip: rect(1px, 2px, 3px, 10%) }
</style></head><body>
  <div id="commas"></div><div id="spaces"></div><div id="back"></div>
  <div id="bad1"></div><div id="bad2"></div><div id="bad3"></div>
</body></html>)HTML"));
        g_styles = css::resolve_styles(*g_document);
        if (CHECK(style_of("commas").clip)) {
            ComputedStyle::ClipRect const& rect = *style_of("commas").clip;
            CHECK(rect.top && close(*rect.top, 1));
            CHECK(rect.right && close(*rect.right, 20));
            CHECK(rect.bottom && close(*rect.bottom, 20)); // 2em of 10px
            CHECK(!rect.left);
        }
        CHECK(style_of("spaces").clip && style_of("spaces").clip->right && close(*style_of("spaces").clip->right, 5));
        CHECK(!style_of("back").clip);
        CHECK(!style_of("bad1").clip); // three sides
        CHECK(!style_of("bad2").clip); // commas between some sides only
        CHECK(!style_of("bad3").clip); // no percentages
    }

    // --- list-style-image (css-lists-3 §3.1): an image or none, inherited,
    // and the shorthand's picture ---------------------------------------------
    {
        g_document = html::parse_document(std::string_view(R"HTML(<!doctype html>
<html><head><style>
  #img { list-style-image: url(https://example.test/dot.png) }
  #none { list-style-image: url(https://example.test/dot.png); list-style-image: none }
  #short { list-style: square inside url(https://example.test/b.png) }
  #reset { list-style-image: url(https://example.test/dot.png); list-style: disc }
  #grad { list-style-image: linear-gradient(red, blue) }
</style></head><body>
  <ul id="img"><li id="inherits">x</li></ul><ul id="none"></ul><ul id="short"></ul><ul id="reset"></ul><ul id="grad"></ul>
</body></html>)HTML"));
        g_styles = css::resolve_styles(*g_document);
        CHECK(style_of("img").list_style_image && style_of("img").list_style_image->url == "https://example.test/dot.png");
        CHECK(style_of("inherits").list_style_image && style_of("inherits").list_style_image->url == "https://example.test/dot.png");
        CHECK(!style_of("none").list_style_image);
        CHECK(style_of("short").list_style_image && style_of("short").list_style_image->url == "https://example.test/b.png");
        CHECK(style_of("short").list_style_type.css_text() == "square");
        CHECK(style_of("short").list_style_position == css::ListStylePosition::Inside);
        CHECK(!style_of("reset").list_style_image); // the shorthand resets what it leaves out
        CHECK(style_of("grad").list_style_image && style_of("grad").list_style_image->gradient);
    }

    // --- -webkit- aliases (Compatibility Standard §4): read as the standard
    // property, in cascade order, whatever their case, keywords included ----
    {
        g_document = html::parse_document(std::string_view(R"HTML(<!doctype html>
<html><head><style>
  #shadow { -webkit-box-shadow: 1px 2px 3px red }
  #sizing { -WEBKIT-BOX-SIZING: border-box }
  #order1 { -webkit-box-sizing: border-box; box-sizing: content-box }
  #order2 { box-sizing: content-box; -webkit-box-sizing: border-box }
  #parent { box-sizing: border-box }
  #child { -webkit-box-sizing: inherit }
  #radius { -webkit-border-radius: 7px }
  #flex { display: flex; -webkit-flex-direction: column; -webkit-justify-content: center }
  #unknown { -webkit-made-up: 1px }
</style></head><body>
  <div id="shadow"></div><div id="sizing"></div><div id="order1"></div><div id="order2"></div>
  <div id="parent"><div id="child"></div></div><div id="radius"></div><div id="flex"></div><div id="unknown"></div>
</body></html>)HTML"));
        g_styles = css::resolve_styles(*g_document);
        CHECK(style_of("shadow").box_shadow && style_of("shadow").box_shadow->size() == 1);
        CHECK(style_of("sizing").box_sizing == css::BoxSizing::BorderBox);
        CHECK(style_of("order1").box_sizing == css::BoxSizing::ContentBox); // the later of the two wins
        CHECK(style_of("order2").box_sizing == css::BoxSizing::BorderBox);
        CHECK(style_of("child").box_sizing == css::BoxSizing::BorderBox); // inherit through the alias
        CHECK(close(style_of("radius").border_top_left_radius.x.value, 7));
        CHECK(style_of("flex").flex_direction == css::FlexDirection::Column);
        CHECK(css::property_alias_of("-webkit-made-up") == std::nullopt);
        CHECK(css::property_alias_of("-webkit-transition") == std::optional<std::string_view>("transition"));
    }

    // color: currentcolor is color: inherit, whatever a weaker rule said;
    // white-space is a shorthand of how space collapses and whether lines
    // wrap; a corner can be named by its block and inline sides.
    {
        g_document = html::parse_document(std::string_view(R"HTML(<!DOCTYPE html><html><head><style>
  p { color: rgb(255, 0, 0) }
  #current { color: currentColor }
  #wrap { white-space: nowrap; white-space: wrap }
  #keep { white-space: preserve nowrap }
  #lines { white-space: nowrap; white-space: preserve-breaks }
  #pair { white-space: nowrap preserve }
  #bad { white-space: pre; white-space: wrap wrap }
  #ltr { border-start-start-radius: 5px; border-end-end-radius: 9px 3px }
  #rtl { direction: rtl; border-start-start-radius: 5px }
  #down { writing-mode: vertical-rl; border-start-end-radius: 5px }
</style></head><body><div style="color: rgb(0, 128, 0)"><p id="current"></p></div>
  <p id="wrap"></p><p id="keep"></p><p id="lines"></p><p id="pair"></p><p id="bad"></p>
  <div id="ltr"></div><div id="rtl"></div><div id="down"></div>
</body></html>)HTML"));
        g_styles = css::resolve_styles(*g_document);
        CHECK(style_of("current").color == Color::rgb(0, 128, 0));
        CHECK(style_of("wrap").white_space == css::WhiteSpace::Normal);
        CHECK(style_of("keep").white_space == css::WhiteSpace::Pre);
        CHECK(style_of("lines").white_space == css::WhiteSpace::PreLine);
        CHECK(style_of("pair").white_space == css::WhiteSpace::Pre);
        CHECK(style_of("bad").white_space == css::WhiteSpace::Pre); // a part said twice is no value
        CHECK(close(style_of("ltr").border_top_left_radius.x.value, 5));
        CHECK(close(style_of("ltr").border_bottom_right_radius.x.value, 9) && close(style_of("ltr").border_bottom_right_radius.y.value, 3));
        CHECK(close(style_of("rtl").border_top_right_radius.x.value, 5) && close(style_of("rtl").border_top_left_radius.x.value, 0));
        CHECK(close(style_of("down").border_bottom_right_radius.x.value, 5)); // block start is the right, inline end the bottom
        CHECK(css::declaration_is_supported("color", css::parse_component_value_list("currentcolor")));
        CHECK(css::declaration_is_supported("white-space", css::parse_component_value_list("wrap")));
        CHECK(!css::declaration_is_supported("white-space", css::parse_component_value_list("wrap wrap")));
        CHECK(css::declaration_is_supported("border-start-end-radius", css::parse_component_value_list("2px")));
    }

    // --- CSS Color 4 and 5: the other spaces, color-mix(), light-dark() ---
    {
        auto const color = [](std::string_view text) { return css::parse_color_text(text); };
        Color const red = Color::rgb(255, 0, 0);
        // sRGB red written in each space comes back as red.
        CHECK(color("oklch(0.62796 0.25768 29.2339)") == red);
        CHECK(color("oklab(0.62796 0.22486 0.12585)") == red);
        CHECK(color("lab(54.29 80.82 69.89)") == red);
        CHECK(color("lch(54.29 106.84 40.85)") == red);
        CHECK(color("color(xyz 0.4124 0.2126 0.0193)") == red);
        CHECK(color("color(srgb 100% 0% 0%)") == red);
        // A palette color as published (Tailwind's blue-500, #2b7fff).
        CHECK(color("oklch(62.3% 0.214 259.815)") == Color::rgb(43, 127, 255));
        CHECK(color("hwb(120 10% 20%)") == Color::rgb(26, 204, 26));
        CHECK(color("color-mix(in srgb, red, blue)") == Color::rgb(128, 0, 128));
        CHECK(color("color-mix(in srgb, red 30%, blue)") == Color::rgb(77, 0, 179));
        // Mixing with transparent is premultiplied: the color stays, at half.
        CHECK(color("color-mix(in oklab, blue 50%, transparent)") == Color::rgba(0, 0, 255, 128));
        CHECK(color("light-dark(red, blue)") == red);
        CHECK(color("oklch(0.5 0.1 none / 25%)").has_value());
        // Outside sRGB: mapped in, not dropped.
        CHECK(color("color(display-p3 1 0 0)").has_value());
        // Not colors.
        CHECK(!color("oklch(0.5, 0.1, 200)"));
        CHECK(!color("srgb(1 0 0)"));
        CHECK(!color("color(nonsense 1 0 0)"));
        CHECK(!color("color-mix(in srgb, red 0%, blue 0%)"));
        CHECK(!color("color-mix(in srgb longer hue, red, blue)"));
    }

    // --- Columns and breaks (css-multicol-1, css-break-3) ----------------------
    // The shorthand in either order, the rule read as a border is with its
    // color following `color`, the legacy page-break names mapped onto the
    // break longhands, orphans and widows inherited, and the -webkit- names.
    {
        auto document = html::parse_document(R"HTML(<!doctype html><style>
  #a { columns: 12em 3; column-rule: dotted 4px; color: rgb(1, 2, 3) }
  #b { columns: auto 4; column-rule: thin solid rgb(9, 9, 9); column-span: all; column-fill: auto }
  #c { -webkit-columns: 100px; page-break-before: always; page-break-inside: avoid; orphans: 4; widows: 5 }
  #d { break-after: column; box-decoration-break: clone; columns: 0 2 }
  #e { column-count: 0; column-width: -3px; orphans: 0 }
</style><div id=a></div><div id=b></div><div id=c><p id=cc></p></div><div id=d></div><div id=e></div>)HTML");
        css::StyleMap const styles = css::resolve_styles(*document);
        auto const style = [&](std::string_view id) -> ComputedStyle const& { return styles.at(find_by_id(*document, id)); };
        ComputedStyle const& a = style("a");
        CHECK_EQ(a.column_count, 3);
        CHECK(a.column_width && close(*a.column_width, 192.0f));
        CHECK(a.multicol());
        CHECK(a.column_rule.style == css::BorderStyle::Dotted);
        CHECK_EQ(a.column_rule.width, 4.0f);
        CHECK(a.column_rule.current_color && a.column_rule.color == Color::rgb(1, 2, 3));
        ComputedStyle const& b = style("b");
        CHECK_EQ(b.column_count, 4);
        CHECK(!b.column_width);
        CHECK_EQ(b.column_rule.width, 1.0f);
        CHECK(b.column_rule.color == Color::rgb(9, 9, 9));
        CHECK(b.column_span_all);
        CHECK(b.column_fill == ComputedStyle::ColumnFill::Auto);
        ComputedStyle const& c = style("c");
        CHECK(c.column_width && close(*c.column_width, 100.0f));
        CHECK(c.break_before == ComputedStyle::BreakBetween::Page);
        CHECK(c.break_inside == ComputedStyle::BreakInside::Avoid);
        CHECK_EQ(style("cc").orphans, 4);
        CHECK_EQ(style("cc").widows, 5);
        CHECK(!style("cc").multicol());
        ComputedStyle const& d = style("d");
        CHECK(d.break_after == ComputedStyle::BreakBetween::Column);
        CHECK(d.box_decoration_clone);
        CHECK(d.column_width && close(*d.column_width, 0.0f));
        CHECK_EQ(d.column_count, 2);
        // Out of range: ignored, the initial values stay.
        ComputedStyle const& e = style("e");
        CHECK_EQ(e.column_count, 0);
        CHECK(!e.column_width);
        CHECK_EQ(e.orphans, 2);
        CHECK(!e.multicol());
    }

    // The alignment properties (css-align-3): each keeps the words it was
    // written with, folds its keyword for layout, and takes only what its
    // grammar says.
    {
        auto const document = html::parse_document(R"HTML(<!DOCTYPE html><style>
  #a { align-content: unsafe end; justify-content: safe left; align-items: last baseline; align-self: first baseline }
  #b { place-content: baseline; place-items: center legacy right; place-self: safe self-end unsafe start }
  #c { align-content: left; justify-content: baseline; align-items: legacy; justify-self: legacy; align-self: safe stretch; justify-items: legacy start }
  #p { justify-items: left legacy }
  #pc2 { justify-items: start }
  #q { justify-items: center }
  #g { row-gap: calc(5px - 9px); column-gap: -3px; grid-gap: 7px 9px }
</style><div id=a></div><div id=b></div><div id=c></div>
<div id=p><div id=pc><div id=pcc></div></div><div id=pc2><div id=pc2c></div></div></div>
<div id=q><div id=qc style="justify-items: legacy"></div></div><div id=g></div>)HTML");
        css::StyleMap const styles = css::resolve_styles(*document);
        auto const style = [&](std::string_view id) -> ComputedStyle const& { return styles.at(find_by_id(*document, id)); };
        using K = css::AlignmentKeyword;
        ComputedStyle const& a = style("a");
        CHECK(a.align_content_word.keyword == K::End && a.align_content_word.unsafe && !a.align_content_word.safe);
        CHECK(a.align_content == css::AlignContent::FlexEnd);
        CHECK(a.justify_content_word.keyword == K::Left && a.justify_content_word.safe);
        CHECK(a.align_items_word.keyword == K::Baseline && a.align_items_word.last);
        CHECK(a.align_items == css::AlignItems::Baseline);
        CHECK(a.align_self_word.keyword == K::Baseline && !a.align_self_word.last);
        CHECK_EQ(css::alignment_text(a.align_self_word), "baseline"); // `first` is never written
        CHECK_EQ(css::alignment_text(a.align_content_word), "unsafe end");
        // A shorthand's second value left out is the first again, but
        // `start` after a baseline in place-content.
        ComputedStyle const& b = style("b");
        CHECK(b.align_content_word.keyword == K::Baseline && b.justify_content_word.keyword == K::Start);
        CHECK(b.align_items_word.keyword == K::Center);
        CHECK(b.justify_items_word.keyword == K::Right && b.justify_items_word.legacy);
        CHECK_EQ(css::alignment_text(b.justify_items_word), "legacy right");
        CHECK(b.align_self_word.keyword == K::SelfEnd && b.align_self_word.safe);
        CHECK(b.justify_self_word.keyword == K::Start && b.justify_self_word.unsafe);
        CHECK_EQ(css::place_text(b.align_self_word, b.justify_self_word), "safe self-end unsafe start");
        CHECK_EQ(css::place_text(a.align_items_word, a.align_items_word), "last baseline");
        // What a grammar does not take leaves the initial value.
        ComputedStyle const& c = style("c");
        CHECK(c.align_content_word == css::AlignmentWord {});
        CHECK(c.justify_content_word == css::AlignmentWord {});
        CHECK(c.align_items_word == css::AlignmentWord {});
        CHECK(c.justify_self_word.keyword == K::Auto && c.align_self_word.keyword == K::Auto);
        CHECK(c.justify_items_word == css::AlignmentWord {});
        // justify-items: legacy is handed on while each child keeps it, and
        // alone it is normal where the parent's has no `legacy`.
        CHECK(style("pc").justify_items_word.keyword == K::Left && style("pc").justify_items_word.legacy);
        CHECK(style("pc").justify_items == css::AlignItems::FlexStart);
        CHECK(style("pcc").justify_items_word.legacy);
        CHECK(style("pc2").justify_items_word.keyword == K::Start && !style("pc2").justify_items_word.legacy);
        CHECK(style("pc2c").justify_items_word == css::AlignmentWord {});
        CHECK(style("qc").justify_items_word == css::AlignmentWord {});
        // A gutter: math that comes to less than nothing is nothing, a
        // negative length is no value, and the grid- names are the same
        // properties.
        ComputedStyle const& g = style("g");
        CHECK(!g.row_gap_normal && close(g.row_gap.value, 7.0f));
        CHECK(!g.column_gap_normal && close(g.column_gap.value, 9.0f));
    }
    {
        auto const document = html::parse_document(
            "<!DOCTYPE html><div id=g style='row-gap: calc(5px - 9px); column-gap: -3px'></div>");
        css::StyleMap const styles = css::resolve_styles(*document);
        ComputedStyle const& g = styles.at(find_by_id(*document, "g"));
        CHECK(!g.row_gap_normal && close(g.row_gap.value, 0.0f));
        CHECK(g.column_gap_normal);
    }

    // A field's words do not take after those around it (HTML, "Form
    // controls" of the rendering section): they begin at its start, without
    // the spacing, the case, the indent and the shadow of the page's own. A
    // button's are in its middle; and a page that says otherwise is heard.
    {
        auto const document = html::parse_document(
            "<!DOCTYPE html><style>.own { text-align: right; letter-spacing: 3px }</style><div style='text-align: center; "
            "letter-spacing: 2px; word-spacing: 2px; text-transform: uppercase; text-indent: 9px; text-shadow: 1px 1px red'>"
            "<input id=i><textarea id=t></textarea><select id=s></select><button id=b></button><input type=submit id=u>"
            "<input id=o class=own><span id=p></span></div>");
        css::StyleMap const styles = css::resolve_styles(*document);
        for (std::string_view const id : { "i", "t", "s", "b", "u" }) {
            ComputedStyle const& c = styles.at(find_by_id(*document, id));
            CHECK(c.text_align == (id == "b" || id == "u" ? css::TextAlign::Center : css::TextAlign::Start));
            CHECK(close(c.letter_spacing, 0) && close(c.word_spacing, 0) && close(c.text_indent.value, 0));
            CHECK(c.text_transform == css::TextTransform::None);
            CHECK(!c.text_shadow || c.text_shadow->empty());
        }
        ComputedStyle const& own = styles.at(find_by_id(*document, "o"));
        CHECK(own.text_align == css::TextAlign::Right && close(own.letter_spacing, 3));
        ComputedStyle const& plain = styles.at(find_by_id(*document, "p"));
        CHECK(plain.text_align == css::TextAlign::Center && close(plain.letter_spacing, 2) && plain.text_shadow);
    }

    return sashfold::test::report("style-resolver");
}
