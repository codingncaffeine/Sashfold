#include "Test.h"

#include "bindings/Realm.h"
#include "css/ComputedStyle.h"
#include "css/Selector.h"
#include "css/StyleResolver.h"
#include "css/Stylesheets.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "net/Url.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The id and class names an element keeps for its selectors
// (dom::Element::selector_names), the rule index keyed by them, and the
// selector queries. After every way a script or the parser can give an
// element an id or a class, three answers are checked against ones worked
// out here from the attributes alone: the names kept, what the matcher and
// the queries say (in script), and which rules the style resolution
// applies (through the rule index and its ancestor filter).

using namespace sashfold;

namespace {

struct Page {
    std::unique_ptr<dom::Document> document = std::make_unique<dom::Document>();
    std::unique_ptr<bindings::Realm> realm;
    std::string console;

    explicit Page(std::string_view html)
    {
        bindings::HostHooks hooks;
        hooks.console = [this](std::string_view level, std::string_view message) {
            console += std::string(level) + ":" + std::string(message) + "|";
        };
        hooks.now = [] { return 1000.0; };
        realm = std::make_unique<bindings::Realm>(*document, *net::parse_url("https://example.test/page.html"), std::move(hooks));
        html::parse_document_bytes_into(*document, html, realm.get());
        realm->document_parsed();
    }

    void run(std::string_view source, int line)
    {
        js::Outcome const outcome = realm->run(source, "<test>");
        if (!outcome.ok)
            test::fail("threw " + realm->interpreter().describe(outcome.value) + " running: " + std::string(source), __FILE__, line);
    }
    std::string string(std::string_view source, int line)
    {
        js::Outcome const outcome = realm->run(source, "<test>");
        if (!outcome.ok || !outcome.value.is_string()) {
            test::fail((outcome.ok ? "not a string: " : "threw " + realm->interpreter().describe(outcome.value) + " evaluating: ") + std::string(source),
                __FILE__, line);
            return "?";
        }
        return outcome.value.as_string()->to_utf8();
    }
};

// What the matcher, the queries and closest() answer, against what the
// attributes say as read in script: a class is a word of the class
// attribute split at the tokenizer's whitespace (tab, newline, form feed,
// space), an id the whole id attribute, both compared without ASCII case in
// a quirks-mode document. Names that need no escape, so the selector text
// is the name with its sigil. Lists every disagreement; empty when none.
constexpr std::string_view oracle = R"JS(
var WORDS = /[ \t\n\f]+/;
var NAMES = ['a', 'A', 'b', 'B', 'c', 'd', 'dup', 'Mixed', 'mixed', 'MIXED', '\u00e9', '\u00c9', 'x-y', 'new', 'zz', 'k',
    'Foo', 'foo', 'Bar', 'bar', 'clone', 'sa', 'in', 'ti', 'p1', 'p2', 'p3', 'g', 'fo'];
function words(e) { var v = e.getAttribute('class'); return v === null ? [] : v.split(WORDS).filter(function (w) { return w !== ''; }); }
function lower(s) { return s.replace(/[A-Z]/g, function (c) { return c.toLowerCase(); }); }
function same(e, a, b) { return e.ownerDocument.compatMode === 'BackCompat' ? lower(a) === lower(b) : a === b; }
function hasClass(e, n) { return words(e).some(function (w) { return same(e, w, n); }); }
function hasId(e, n) { var v = e.getAttribute('id'); return v !== null && same(e, v, n); }
function describe(e) { return '<' + e.localName + ' id=' + e.getAttribute('id') + ' class=' + JSON.stringify(e.getAttribute('class')) + '>'; }
function under(root) {
    var out = [];
    (function walk(n) { for (var c = n.firstChild; c; c = c.nextSibling) { if (c.nodeType === 1) { out.push(c); walk(c); } } })(root);
    return out;
}
function agree(root) {
    var bad = [];
    var all = under(root);
    all.forEach(function (e) {
        NAMES.forEach(function (n) {
            if (e.matches('.' + n) !== hasClass(e, n)) bad.push('.' + n + ' on ' + describe(e));
            if (e.matches('#' + n) !== hasId(e, n)) bad.push('#' + n + ' on ' + describe(e));
            if (e.matches('div .' + n + ', span#' + n) !== (hasClass(e, n) && all.concat([root]).some(function (a) { return a !== e && a.nodeType === 1 && a.localName === 'div' && a.contains(e); })
                    || hasId(e, n) && e.localName === 'span'))
                bad.push('div .' + n + ', span#' + n + ' on ' + describe(e));
        });
        var up = null;
        for (var a = e; a && a.nodeType === 1; a = a.parentNode) { if (hasClass(a, 'a')) { up = a; break; } }
        if (e.closest('.a') !== up) bad.push('closest(.a) from ' + describe(e));
    });
    var MORE = ['p', 'P', 'span', 'b', 'foreignObject', 'foreignobject', 'g', 'G', '*', 'p::before', '.a, p::after', 'div::before, span',
        '#zz, .k', 'b, .A', '.dup.k, #Foo', '[class] .dup', 'span#in.a', 'svg > *', ':not(span)', 'div > b, i'];
    MORE.forEach(function (selector) {
        var want = all.filter(function (e) { return e.matches(selector); });
        var got = Array.prototype.slice.call(root.querySelectorAll(selector));
        if (got.length !== want.length || got.some(function (g, i) { return g !== want[i]; }))
            bad.push('querySelectorAll(' + selector + ') ' + got.length + ' of ' + want.length);
        if (root.querySelector(selector) !== (want.length ? want[0] : null)) bad.push('querySelector(' + selector + ')');
    });
    NAMES.forEach(function (n) {
        ['.', '#', 'p.', ':not(.x) > .'].forEach(function (sigil) {
            var selector = sigil + n;
            var want = all.filter(function (e) { return e.matches(selector); });
            var got = Array.prototype.slice.call(root.querySelectorAll(selector));
            if (got.length !== want.length || got.some(function (g, i) { return g !== want[i]; }))
                bad.push('querySelectorAll(' + selector + ') ' + got.length + ' of ' + want.length);
            if (root.querySelector(selector) !== (want.length ? want[0] : null)) bad.push('querySelector(' + selector + ')');
        });
    });
    return bad.join('; ');
}
'';
)JS";

// --- What the attributes say, worked out here ------------------------------

std::uint32_t folded(char prefix, std::string_view text)
{
    std::string bytes;
    if (prefix != '\0')
        bytes += prefix;
    for (char const c : text)
        bytes += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    std::uint32_t hash = 2166136261u;
    for (char const c : bytes) {
        hash ^= static_cast<unsigned char>(c);
        hash *= 16777619u;
    }
    return hash;
}

dom::Attr const* written(dom::Element const& element, std::string_view name)
{
    for (dom::Attr const& attribute : element.attributes()) {
        if (attribute.qualified_name() == name)
            return &attribute;
    }
    return nullptr;
}

std::vector<std::string> written_classes(dom::Element const& element)
{
    std::vector<std::string> out;
    dom::Attr const* const attribute = written(element, "class");
    if (!attribute)
        return out;
    std::string word;
    for (char const c : attribute->value + " ") {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\f') {
            if (!word.empty())
                out.push_back(word);
            word.clear();
        } else {
            word += c;
        }
    }
    return out;
}

bool quirks(dom::Element const& element) { return element.document().quirks_mode == dom::QuirksMode::Yes; }

bool same_name(dom::Element const& element, std::string_view a, std::string_view b)
{
    if (!quirks(element))
        return a == b;
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char const x = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
        char const y = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
        if (x != y)
            return false;
    }
    return true;
}

std::string described(dom::Element const& element)
{
    dom::Attr const* const id = written(element, "id");
    return "<" + element.local_name() + " id=" + (id ? id->value : "(none)") + ">";
}

template <typename Visit> void for_each_element(dom::Node const& node, Visit const& visit)
{
    for (dom::Node const* child : node.children()) {
        if (!child->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*child);
        visit(element);
        for_each_element(element, visit);
        if (dom::ShadowRoot const* const shadow = element.shadow_root())
            for_each_element(*shadow, visit);
        if (dom::Node const* const content = element.template_content())
            for_each_element(*content, visit);
    }
}

// The names every element of the document keeps, against its attributes.
void check_names(dom::Document const& document, int line)
{
    for_each_element(document, [&](dom::Element const& element) {
        dom::Element::SelectorNames const& names = element.selector_names();
        dom::Attr const* const id = written(element, "id");
        if (names.has_id != (id != nullptr) || (id && (names.id.text != id->value || names.id.hash != folded('#', id->value))))
            test::fail("the id kept for " + described(element) + " is not its attribute's", __FILE__, line);
        std::vector<std::string> const classes = written_classes(element);
        bool same = names.classes.size() == classes.size();
        for (std::size_t i = 0; same && i < classes.size(); ++i)
            same = names.classes[i].text == classes[i] && names.classes[i].hash == folded('.', classes[i]);
        if (!same)
            test::fail("the classes kept for " + described(element) + " are not its attribute's", __FILE__, line);
        bool hashes = names.attribute_hashes.size() == element.attributes().size();
        for (std::size_t i = 0; hashes && i < element.attributes().size(); ++i)
            hashes = names.attribute_hashes[i] == folded('\0', element.attributes()[i].qualified_name());
        if (!hashes)
            test::fail("the attribute names kept for " + described(element) + " are not its attributes'", __FILE__, line);
        for (dom::Attr const& attribute : element.attributes()) {
            if ((names.attribute_bits & dom::attribute_name_bit(attribute.qualified_name())) == 0)
                test::fail("no bit for the attribute " + attribute.qualified_name() + " of " + described(element), __FILE__, line);
        }
        if (element.type_hash() != folded('\0', element.local_name()))
            test::fail("the type hash of " + described(element) + " is not its name's", __FILE__, line);
    });
}

// The probes of the style check: each a selector, and whether an element
// answers it, worked out from the attributes.
struct Probe {
    std::string selector;
    std::function<bool(dom::Element const&)> answers;
};

std::vector<Probe> probes()
{
    std::vector<Probe> out;
    for (std::string const name : { "a", "A", "b", "B", "dup", "Mixed", "mixed", "\u00e9", "\u00c9", "x-y", "new", "zz", "k", "Foo", "foo" }) {
        out.push_back({ "." + name, [name](dom::Element const& element) {
                           for (std::string const& word : written_classes(element)) {
                               if (same_name(element, word, name))
                                   return true;
                           }
                           return false;
                       } });
        out.push_back({ "#" + name, [name](dom::Element const& element) {
                           dom::Attr const* const id = written(element, "id");
                           return id && same_name(element, id->value, name);
                       } });
    }
    // Compounds of several names, filed under the one the fewest of these
    // rules share: here a later class (B, k) or the type (span, b) rather
    // than dup, which many of them name.
    struct Compound {
        std::string type;
        std::string id;
        std::vector<std::string> classes;
    };
    for (Compound const& compound : std::vector<Compound> { { "", "", { "dup", "B" } }, { "span", "", { "dup", "k" } }, { "", "", { "k", "dup" } },
             { "b", "", { "dup" } }, { "div", "", { "a", "dup" } }, { "p", "Mixed", { "dup", "Mixed" } }, { "", "", { "b", "a" } } }) {
        std::string selector = compound.type + (compound.id.empty() ? "" : "#" + compound.id);
        for (std::string const& name : compound.classes)
            selector += "." + name;
        out.push_back({ selector, [compound](dom::Element const& element) {
                           if (!compound.type.empty() && !(element.is_html() && element.local_name() == compound.type))
                               return false;
                           if (!compound.id.empty()) {
                               dom::Attr const* const id = written(element, "id");
                               if (!id || !same_name(element, id->value, compound.id))
                                   return false;
                           }
                           for (std::string const& name : compound.classes) {
                               bool found = false;
                               for (std::string const& word : written_classes(element))
                                   found = found || same_name(element, word, name);
                               if (!found)
                                   return false;
                           }
                           return true;
                       } });
    }
    // Through the ancestor filter: an ancestor's class, id and type.
    out.push_back({ ".a span", [](dom::Element const& element) {
                       if (element.local_name() != "span" || !element.is_html())
                           return false;
                       for (dom::Node const* up = element.parent(); up && up->is_element(); up = up->parent()) {
                           for (std::string const& word : written_classes(static_cast<dom::Element const&>(*up))) {
                               if (same_name(element, word, "a"))
                                   return true;
                           }
                       }
                       return false;
                   } });
    out.push_back({ "#Mixed > *", [](dom::Element const& element) {
                       dom::Node const* const up = element.parent();
                       if (!up || !up->is_element())
                           return false;
                       dom::Attr const* const id = written(static_cast<dom::Element const&>(*up), "id");
                       return id && same_name(element, id->value, "Mixed");
                   } });
    for (std::string const type : { "div", "DIV", "foreignObject", "foreignobject", "g" }) {
        out.push_back({ type, [type](dom::Element const& element) {
                           if (element.is_html()) {
                               if (element.local_name().size() != type.size())
                                   return false;
                               for (std::size_t i = 0; i < type.size(); ++i) {
                                   char const c = (type[i] >= 'A' && type[i] <= 'Z') ? static_cast<char>(type[i] - 'A' + 'a') : type[i];
                                   if (element.local_name()[i] != c)
                                       return false;
                               }
                               return true;
                           }
                           return element.local_name() == type;
                       } });
    }
    // The root element alone, and selectors whose pseudo-element stays in
    // the compound: no element at all.
    out.push_back({ ":root", [](dom::Element const& element) {
                       return element.parent() != nullptr && element.parent()->type() == dom::NodeType::Document;
                   } });
    out.push_back({ ":root[dark]", [](dom::Element const& element) {
                       return element.parent() != nullptr && element.parent()->type() == dom::NodeType::Document && written(element, "dark") != nullptr;
                   } });
    out.push_back({ "::view-transition-old(*)", [](dom::Element const&) { return false; } });
    out.push_back({ "div::-webkit-scrollbar", [](dom::Element const&) { return false; } });
    out.push_back({ "[dark] [hidden]", [](dom::Element const& element) {
                       if (written(element, "hidden") == nullptr)
                           return false;
                       for (dom::Node const* up = element.parent(); up && up->is_element(); up = up->parent()) {
                           if (written(static_cast<dom::Element const&>(*up), "dark"))
                               return true;
                       }
                       return false;
                   } });
    for (std::string const name :
        { "data-x", "data-y", "xlink:href", "class", "id", "q:class", "hidden", "dark", "width", "value", "selected", "src", "r:foo", "data-n69" }) {
        std::string escaped;
        for (char const c : name)
            escaped += c == ':' ? std::string("\\:") : std::string(1, c);
        out.push_back({ "[" + escaped + "]", [name](dom::Element const& element) { return written(element, name) != nullptr; } });
    }
    return out;
}

// Which rules the resolution applies to each element of the document's
// tree, against the probes: rule i sets --p<i> to yes, and a rule every
// element matches sets them all to no first.
void check_styles(dom::Document const& document, int line)
{
    std::vector<Probe> const all = probes();
    std::string sheet = "* {";
    for (std::size_t i = 0; i < all.size(); ++i)
        sheet += " --p" + std::to_string(i) + ": no;";
    sheet += " }\n";
    for (std::size_t i = 0; i < all.size(); ++i)
        sheet += all[i].selector + " { --p" + std::to_string(i) + ": yes; }\n";
    css::StyleMap const styles = css::resolve_styles(document, { css::SheetSource(sheet, std::nullopt) });
    std::size_t checked = 0;
    std::function<void(dom::Node const&)> walk = [&](dom::Node const& node) {
        for (dom::Node const* child : node.children()) {
            if (!child->is_element())
                continue;
            auto const& element = static_cast<dom::Element const&>(*child);
            auto const found = styles.find(&element);
            if (found == styles.end()) {
                // A host's child that no slot takes is in no box tree.
                if (!(node.is_element() && static_cast<dom::Element const&>(node).shadow_root()))
                    test::fail("no style for " + described(element), __FILE__, line);
                continue;
            }
            for (std::size_t i = 0; i < all.size(); ++i) {
                bool applied = false;
                if (found->second.custom) {
                    if (std::vector<css::ComponentValue> const* const value = found->second.custom->find("--p" + std::to_string(i))) {
                        for (css::ComponentValue const& part : *value) {
                            if (part.is_token(css::Token::Type::Ident))
                                applied = part.token().value == "yes";
                        }
                    }
                }
                if (applied != all[i].answers(element))
                    test::fail("the rule " + all[i].selector + (applied ? " applied to " : " did not apply to ") + described(element), __FILE__, line);
                ++checked;
            }
            walk(element);
        }
    };
    walk(document);
    if (checked == 0)
        test::fail("the style check checked nothing", __FILE__, line);
}

// Every check, after one change.
void settle(Page& page, std::string_view roots, int line)
{
    check_names(*page.document, line);
    check_styles(*page.document, line);
    std::string const disagreements = page.string("[" + std::string(roots) + "].map(agree).filter(Boolean).join(' | ')", line);
    if (!disagreements.empty())
        test::fail("the selectors disagree with the attributes: " + disagreements, __FILE__, line);
}

constexpr std::string_view body = R"HTML(<body>
<div id=p1 class="  a	b
c&#12;dup  dup ">one</div>
<div id=p2 class="">two</div>
<div id=p3 class=" &#9; ">three</div>
<p id=Mixed class="Mixed &#xe9; x-y"><span class=dup>in</span></p>
<span id=&#xc9; class=&#xc9;></span>
<svg id=s><foreignObject id=fo class=A></foreignObject><g id=g class="k b"></g></svg>
<div id=host></div>
<div class=a><p><span id=deep class=k>a</span></p></div>
<div class="b A"><span class=c>A</span></div>
<section><span class="dup k" id=sk></span><b class="B dup"></b><div class="dup a"><b class=dup></b></div></section>
<template id=t><i class=a id=ti></i></template>
</body>)HTML";

void run_the_changes(Page& page)
{
    page.run(oracle, __LINE__);
    page.run("var p1 = document.getElementById('p1'), p2 = document.getElementById('p2'), p3 = document.getElementById('p3');"
             "var g = document.getElementById('g'), host = document.getElementById('host');",
        __LINE__);
    settle(page, "document", __LINE__);

    // setAttribute, on an attribute there and one that is not.
    page.run("p2.setAttribute('class', 'new a'); p2.setAttribute('id', 'b'); p3.setAttribute('title', 't');", __LINE__);
    settle(page, "document", __LINE__);
    // removeAttribute.
    page.run("p1.removeAttribute('class'); p3.removeAttribute('id');", __LINE__);
    settle(page, "document", __LINE__);
    // className.
    page.run("p3.className = 'A\\ta\\fMIXED';", __LINE__);
    settle(page, "document", __LINE__);
    // classList: add, remove, toggle, replace.
    page.run("p1.classList.add('zz', 'a');", __LINE__);
    settle(page, "document", __LINE__);
    page.run("p1.classList.remove('zz'); p1.classList.toggle('b');", __LINE__);
    settle(page, "document", __LINE__);
    page.run("p1.classList.toggle('b'); p1.classList.replace('a', 'Mixed');", __LINE__);
    settle(page, "document", __LINE__);
    page.run("document.getElementById('deep').parentNode.className = 'a';", __LINE__);
    settle(page, "document", __LINE__);
    // The id property.
    page.run("p1.id = 'dup'; p2.id = '';", __LINE__);
    settle(page, "document", __LINE__);
    // setAttributeNode, and the value of an attribute node set while it is
    // on the element.
    page.run("var at = document.createAttribute('class'); at.value = 'x-y \\u00e9'; p3.setAttributeNode(at);", __LINE__);
    settle(page, "document", __LINE__);
    page.run("at.value = 'b';", __LINE__);
    settle(page, "document", __LINE__);
    page.run("p2.attributes.getNamedItem('class').value = 'zz a'; p2.attributes[0].value = 'mixed';", __LINE__);
    settle(page, "document", __LINE__);
    page.run("var idNode = document.createAttribute('id'); idNode.value = 'k'; g.setAttributeNode(idNode); idNode.value = 'foo';", __LINE__);
    settle(page, "document", __LINE__);
    // toggleAttribute, and attributes in namespaces: a prefixed one is not
    // the class, an unprefixed one in a namespace is when it comes first.
    page.run("p3.toggleAttribute('id'); p3.setAttributeNS('http://www.w3.org/1999/xlink', 'xlink:href', '#x');"
             "p3.setAttributeNS('urn:x', 'q:class', 'zz'); p1.setAttributeNS('urn:x', 'class', 'k');"
             "p1.setAttribute('data-x', '');",
        __LINE__);
    settle(page, "document", __LINE__);
    // Attribute names as the attribute buckets see them: an attribute set
    // in no namespace keeps its case, and the selector's name is lowercase.
    page.run("p1.setAttributeNS(null, 'Data-Y', ''); p2.setAttribute('DATA-Y', ''); g.setAttribute('hidden', '');"
             "document.documentElement.setAttribute('dark', ''); document.getElementById('deep').setAttribute('hidden', '');",
        __LINE__);
    settle(page, "document", __LINE__);
    page.run("document.documentElement.removeAttribute('dark'); p2.toggleAttribute('hidden');", __LINE__);
    settle(page, "document", __LINE__);
    // cloneNode: the clone has the names its attributes say, and changes
    // to either leave the other's alone.
    page.run("var c = p1.cloneNode(true); document.body.appendChild(c);", __LINE__);
    settle(page, "document", __LINE__);
    page.run("c.id = 'clone'; p1.className = 'B b';", __LINE__);
    settle(page, "document", __LINE__);
    // Elements innerHTML makes, and a shadow root's.
    page.run("host.innerHTML = '<b class=\"a\\fb\" id=A>in</b><b class=dup></b><span id=in class=a></span>';", __LINE__);
    settle(page, "document", __LINE__);
    page.run("var sr = host.attachShadow({ mode: 'open' }); sr.innerHTML = '<p class=a id=sa></p><div class=b><span class=dup></span></div>';",
        __LINE__);
    settle(page, "document, sr", __LINE__);
    page.run("sr.querySelector('.b').className = 'dup a';", __LINE__);
    settle(page, "document, sr", __LINE__);
    // A fragment, and a template's contents.
    page.run("var f = document.createDocumentFragment(); var fd = document.createElement('div'); fd.className = 'a b'; fd.id = 'Foo';"
             "fd.innerHTML = '<p class=dup><span id=zz class=k></span></p>'; f.appendChild(fd);"
             "var t = document.getElementById('t');",
        __LINE__);
    settle(page, "document, sr, f, t.content", __LINE__);
    page.run("t.content.firstChild.classList.add('zz');", __LINE__);
    settle(page, "document, sr, f, t.content", __LINE__);
    // SVG elements: the class attribute, and its animated string.
    page.run("g.setAttribute('class', 'a Foo'); document.getElementById('fo').className.baseVal = 'dup';", __LINE__);
    settle(page, "document", __LINE__);
    // Between documents of the two modes: one parsed in quirks mode, and
    // one in no-quirks mode. An element moved over takes the mode of the
    // document it is in.
    page.run("var qd = new DOMParser().parseFromString('<p class=Foo id=Bar>q<span class=MIXED></span></p>', 'text/html');"
             "var nd = new DOMParser().parseFromString('<!DOCTYPE html><p class=Foo id=Bar>n<span class=MIXED></span></p>', 'text/html');",
        __LINE__);
    CHECK_EQ(page.string("qd.compatMode + ' ' + nd.compatMode", __LINE__), "BackCompat CSS1Compat");
    settle(page, "document, sr, f, t.content, qd, nd", __LINE__);
    page.run("document.body.appendChild(document.adoptNode(qd.querySelector('p'))); document.body.appendChild(document.importNode(nd.querySelector('p'), true));"
             "qd.body.appendChild(qd.adoptNode(document.getElementById('Mixed'))); qd.body.appendChild(qd.importNode(p3, true));"
             "nd.body.appendChild(nd.importNode(c, true));",
        __LINE__);
    settle(page, "document, sr, f, t.content, qd, nd", __LINE__);
    page.run("qd.querySelector('#Mixed').className = 'foo A'; nd.querySelector('#clone').setAttribute('class', 'MIXED');", __LINE__);
    settle(page, "document, sr, f, t.content, qd, nd", __LINE__);
    CHECK_EQ(page.console, "");
}

void test_in_a_no_quirks_document()
{
    Page page(std::string("<!DOCTYPE html>") + std::string(body));
    CHECK(page.document->quirks_mode == dom::QuirksMode::No);
    run_the_changes(page);
}

void test_in_a_quirks_mode_document()
{
    Page page(body);
    CHECK(page.document->quirks_mode == dom::QuirksMode::Yes);
    run_the_changes(page);
}

// The checks above must be able to see a stale name: an element whose
// names were read before its class was written differently, with the names
// read again only because the attribute changed.
void test_the_checks_see_a_change()
{
    Page page("<!DOCTYPE html><div id=d class=a></div>");
    page.run(oracle, __LINE__);
    dom::Element& element = *static_cast<dom::Element*>(page.document->children().back()->children().back()->children().front());
    CHECK(element.selector_names().classes.size() == 1);
    page.run("document.getElementById('d').className = 'b c';", __LINE__);
    CHECK(element.selector_names().classes.size() == 2);
    CHECK_EQ(page.string("agree(document)", __LINE__), "");
}

// The parser upgrades a custom element with its attributes taken away
// while the constructor runs, then gives them back: names read during the
// constructor must not stand once they are back.
void test_an_upgrade_by_the_parser()
{
    Page page("<!DOCTYPE html><body><script>"
              "window.seen = [];"
              "customElements.define('x-up', class extends HTMLElement { constructor() { super();"
              " seen.push(this.attributes.length + ' ' + this.matches('.a') + ' ' + this.matches('#Foo') + ' ' + this.matches('[dark]')); } });"
              "</script><x-up class='a k' id=Foo dark></x-up><div class=a><x-up class='b dup' id=zz hidden></x-up></div></body>");
    page.run(oracle, __LINE__);
    CHECK_EQ(page.string("seen.join(', ')", __LINE__), "0 false false false, 0 false false false");
    settle(page, "document", __LINE__);
    page.run("document.body.insertAdjacentHTML('beforeend', '<x-up class=Mixed id=k data-x></x-up>');", __LINE__);
    settle(page, "document", __LINE__);
}

// Attributes the parser adds to the html and body elements already made,
// after a script has matched them without those attributes.
void test_attributes_the_parser_adds_late()
{
    Page page("<!DOCTYPE html><html><body><p class=dup>x</p><script>"
              "window.early = document.body.matches('.k') + ' ' + document.documentElement.matches('[dark]') + ' '"
              " + document.querySelector('body#zz') + ' ' + document.querySelector('[dark]');"
              "</script><body class=k id=zz hidden><html dark></body></html>");
    page.run(oracle, __LINE__);
    CHECK_EQ(page.string("early", __LINE__), "false false null null");
    CHECK_EQ(page.string("document.body.className + ' ' + document.documentElement.hasAttribute('dark')", __LINE__), "k true");
    settle(page, "document", __LINE__);
}

// Elements the constructors make with attributes, an element with more
// attributes than the bits that stand for them, and attribute nodes whose
// prefix changes the attribute's qualified name.
void test_attributes_by_other_paths()
{
    Page page(std::string("<!DOCTYPE html>") + std::string(body));
    page.run(oracle, __LINE__);
    page.run("var img = new Image(3, 4); var opt = new Option('t', 'v', true, true); var au = new Audio('a.ogg');"
             "document.body.appendChild(img); document.body.appendChild(opt); document.body.appendChild(au);",
        __LINE__);
    settle(page, "document", __LINE__);
    page.run("img.className = 'a'; img.removeAttribute('width'); opt.removeAttribute('value'); au.setAttribute('id', 'zz');", __LINE__);
    settle(page, "document", __LINE__);
    page.run("var many = document.createElement('div'); many.className = 'k';"
             "for (var i = 0; i < 70; i++) many.setAttribute('data-n' + i, '');"
             "many.setAttribute('data-x', ''); document.body.appendChild(many);",
        __LINE__);
    settle(page, "document", __LINE__);
    page.run("many.removeAttribute('data-x'); many.removeAttribute('data-n69'); many.removeAttribute('class');", __LINE__);
    settle(page, "document", __LINE__);
    page.run("var pre = document.getElementById('p2'); pre.setAttributeNS('urn:x', 'q:foo', '');"
             "pre.setAttributeNode(document.createAttributeNS('urn:x', 'r:foo'));",
        __LINE__);
    CHECK_EQ(page.string("pre.getAttributeNodeNS('urn:x', 'foo').name", __LINE__), "r:foo");
    settle(page, "document", __LINE__);
    page.run("pre.attributes.removeNamedItemNS('urn:x', 'foo'); pre.attributes.setNamedItem(document.createAttribute('dark'));", __LINE__);
    settle(page, "document", __LINE__);
}

// The root element replaced: the rules of :root follow the element whose
// parent is the document, whatever its name.
void test_the_root_element_replaced()
{
    Page page(std::string("<!DOCTYPE html>") + std::string(body));
    page.run(oracle, __LINE__);
    page.run("var oldRoot = document.documentElement; var oldBody = document.body; document.removeChild(oldRoot);"
             "var main = document.createElement('main'); main.setAttribute('dark', ''); main.className = 'k';"
             "document.appendChild(main); main.appendChild(oldBody); oldBody.appendChild(oldRoot);",
        __LINE__);
    CHECK_EQ(page.string("document.documentElement.localName", __LINE__), "main");
    settle(page, "document", __LINE__);
    page.run("main.removeAttribute('dark'); oldRoot.setAttribute('dark', '');", __LINE__);
    settle(page, "document", __LINE__);
}

// Elements made in a namespace and a case of their own, in an HTML document
// and in one createDocument makes: a type selector ignores ASCII case for an
// HTML element only, and a query answers as the matcher does.
void test_names_in_other_namespaces()
{
    Page page("<!DOCTYPE html><body></body>");
    page.run(oracle, __LINE__);
    page.run("var HTML = 'http://www.w3.org/1999/xhtml', SVG = 'http://www.w3.org/2000/svg';"
             "var made = [[HTML, 'DIV', 'a'], [HTML, 'DiV', 'k'], [HTML, 'div', 'Foo'], [SVG, 'foreignObject', 'b'], [SVG, 'foreignobject', 'dup'],"
             " [SVG, 'G', 'a'], [SVG, 'g', 'A'], ['urn:x', 'div', 'k'], [null, 'DIV', 'dup'], [HTML, 'x-Y', 'b'], [HTML, 'SVG', 'k']];"
             "function build(d, under, list) { list.forEach(function (m, i) { var e = d.createElementNS(m[0], m[1]); e.setAttribute('class', m[2]);"
             " e.setAttribute('id', 'n' + i); under.appendChild(e); var inner = d.createElementNS(m[0], m[1]); inner.setAttribute('class', 'zz');"
             " e.appendChild(inner); }); }"
             // The checks of agree() and check_styles() take a type name of
             // an HTML element to be lowercase: elements named otherwise go
             // in fragments, which only typeAgree() reads.
             "var plain = made.filter(function (m) { return m[0] !== HTML || m[1] === m[1].toLowerCase(); });"
             "var xd = document.implementation.createDocument('urn:x', 'top', null);"
             "var fd = document.createDocumentFragment(), fx = xd.createDocumentFragment();"
             "build(document, document.body, plain); build(xd, xd.documentElement, plain); build(document, fd, made); build(xd, fx, made);"
             "function lowered(s) { return s.replace(/[A-Z]/g, function (c) { return c.toLowerCase(); }); }"
             "function typeAgree(d) { var bad = [];"
             " var all = under(d);"
             " ['div', 'DIV', 'DiV', 'foreignObject', 'foreignobject', 'FOREIGNOBJECT', 'g', 'G', 'x-y', 'x-Y', 'svg', 'SVG', 'top'].forEach(function (t) {"
             "  [t, t + '.zz', t + ' > ' + t, '.k, ' + t, t + ', #nothing'].forEach(function (s) {"
             "   var want = all.filter(function (e) { return e.matches(s); });"
             "   var got = Array.prototype.slice.call(d.querySelectorAll(s));"
             "   if (got.length !== want.length || got.some(function (g, i) { return g !== want[i]; })) bad.push(s + ': ' + got.length + ' of ' + want.length);"
             "   if (d.querySelector(s) !== (want.length ? want[0] : null)) bad.push('first ' + s);"
             "  });"
             "  all.forEach(function (e) { var same = e.namespaceURI === HTML ? lowered(e.localName) === lowered(t) : e.localName === t;"
             "   if (e.matches(t) !== same) bad.push(t + ' on ' + e.namespaceURI + ' ' + e.localName); });"
             " });"
             " return bad.join('; '); }",
        __LINE__);
    CHECK_EQ(page.string("xd.compatMode + ' ' + xd.getElementsByTagName('*').length", __LINE__), "CSS1Compat 15");
    CHECK_EQ(page.string("[document, xd, fd, fx].map(typeAgree).filter(Boolean).join(' | ')", __LINE__), "");
    CHECK_EQ(page.string("[document, xd].map(agree).filter(Boolean).join(' | ')", __LINE__), "");
    check_names(*page.document, __LINE__);
    check_styles(*page.document, __LINE__);
    page.run("document.body.appendChild(document.adoptNode(xd.documentElement)); xd.appendChild(xd.importNode(document.body, true));", __LINE__);
    CHECK_EQ(page.string("[document, xd, fd, fx].map(typeAgree).filter(Boolean).join(' | ')", __LINE__), "");
    CHECK_EQ(page.string("[document, xd].map(agree).filter(Boolean).join(' | ')", __LINE__), "");
    check_names(*page.document, __LINE__);
    check_styles(*page.document, __LINE__);
}

// What :has() answers, against the same relative selector written after
// the element's id: `#e > i + b` finds an element exactly when e has
// `> i + b`. Every combination of combinators up to three compounds deep.
constexpr std::string_view has_oracle = R"JS(
function hasAgree() {
    var bad = [];
    var all = Array.prototype.slice.call(document.querySelectorAll('[id^=h]'));
    var compounds = ['*', '.x', 'b'];
    var leads = ['', '> ', '+ ', '~ '];
    var joins = [' ', ' > ', ' + ', ' ~ '];
    var relative = [];
    leads.forEach(function (l) { compounds.forEach(function (c) {
        relative.push(l + c);
        joins.forEach(function (j) { compounds.forEach(function (d) {
            relative.push(l + c + j + d);
            joins.forEach(function (k) { compounds.forEach(function (e) { relative.push(l + c + j + d + k + e); }); });
        }); });
    }); });
    all.forEach(function (e) {
        relative.forEach(function (r) {
            var want = document.querySelector('#' + e.id + ' ' + r) !== null;
            if (e.matches(':has(' + r + ')') !== want) bad.push(e.id + ':has(' + r + ') ' + !want);
        });
    });
    return all.length + ' ' + relative.length + (bad.length ? ': ' + bad.slice(0, 12).join('; ') + ' (' + bad.length + ')' : '');
}
'';
)JS";

void test_has_against_its_selector_written_out()
{
    Page page("<!DOCTYPE html><body><div id=h0><i id=h1></i><b id=h2 class=x><i id=h3><b id=h4></b></i></b>"
              "<p id=h5><i id=h6 class=x></i><b id=h7><b id=h8 class=x></b><i id=h14></i><b id=h15></b></b></p><b id=h9></b></div>"
              "<i id=h10 class=x><b id=h11><i id=h12><b id=h13 class=x><i id=h16><b id=h17 class=x></b></i></b></i></b></i>"
              "<section id=h18><b id=h19><i id=h20></i></b><i id=h21><b id=h22 class=x></b></i><b id=h23><i id=h24><b id=h25></b></i></b></section>"
              "</body>");
    page.run(has_oracle, __LINE__);
    CHECK_EQ(page.string("hasAgree()", __LINE__), "26 1884");
}

} // namespace

int main()
{
    test_in_a_no_quirks_document();
    test_in_a_quirks_mode_document();
    test_the_checks_see_a_change();
    test_an_upgrade_by_the_parser();
    test_attributes_the_parser_adds_late();
    test_attributes_by_other_paths();
    test_the_root_element_replaced();
    test_names_in_other_namespaces();
    test_has_against_its_selector_written_out();
    return test::report("selector-names");
}
