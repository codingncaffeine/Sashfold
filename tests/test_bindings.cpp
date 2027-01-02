#include "core/Png.h"
#include "JsTest.h"
#include "TestDecoder.h"
#include "WebmBuilder.h"

#include "bindings/LayoutOracle.h"
#include "bindings/Realm.h"
#include "core/Base64.h"
#include "core/Bitmap.h"
#include "css/ComputedStyle.h"
#include "dom/Dom.h"
#include "html/Serializer.h"
#include "html/TreeBuilder.h"
#include "media/VideoPipeline.h"
#include "media/Vp9Accelerator.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// The DOM bindings, the event model and the event loop, driven from the
// outside the way the shell drives them: a page parsed with its scripts
// running, a virtual clock for the timers, hooks the test answers. Every
// realm here runs under heap stress — a collection at every allocation —
// so a wrapper or callback that is not rooted fails the first time.

using namespace sashfold;

namespace {

struct Page {
    std::unique_ptr<dom::Document> document = std::make_unique<dom::Document>();
    std::unique_ptr<bindings::Realm> realm;
    std::string console; // "level:message|"
    double clock = 1000;
    std::map<std::string, std::string> scripts; // URL → source, for <script src>
    std::vector<std::string> fetched;
    std::vector<net::Url> navigations;
    std::vector<net::Url> fragment_navigations; // the page's own moves to a fragment
    // Canned responses for fetch() and XMLHttpRequest by URL, and the
    // requests made: "METHOD url [body]" and every header sent.
    std::map<std::string, net::FetchResponse> responses;
    std::vector<std::string> requests;
    std::vector<std::string> request_headers;

    explicit Page(std::string_view html, std::string const& url = "https://example.test/dir/page.html",
        bindings::HostHooks hooks = {})
    {
        hooks.console = [this](std::string_view level, std::string_view message) {
            console += std::string(level) + ":" + std::string(message) + "|";
        };
        hooks.now = [this] { return clock; };
        // The page's guard is honoured the way the shell's loader honours
        // it: a refused URL is not served.
        hooks.fetch_script = [this](net::Url const& target, net::RequestGuard const& guard) -> std::optional<std::string> {
            if (guard.refusal && guard.refusal(target, false))
                return std::nullopt;
            fetched.push_back(target.serialize());
            auto const it = scripts.find(target.serialize());
            if (it == scripts.end())
                return std::nullopt;
            return it->second;
        };
        hooks.fetch_resource = [this](net::Url const& target, net::ResourceRequest const& request,
                                   net::RequestGuard const& guard) -> net::FetchResult {
            if (guard.refusal) {
                if (std::optional<std::string> refused = guard.refusal(target, false))
                    return { std::nullopt, std::move(*refused) };
            }
            std::string line = request.method + " " + target.serialize();
            if (!request.body.empty())
                line += " " + std::string(request.body.begin(), request.body.end());
            if (!request.credentials)
                line += " (no credentials)";
            requests.push_back(line);
            for (net::Header const& header : request.headers)
                request_headers.push_back(header.name + ": " + header.value);
            auto const it = responses.find(target.serialize());
            if (it == responses.end())
                return { std::nullopt, "no such resource" };
            net::FetchResponse response = it->second;
            if (response.final_url.scheme.empty())
                response.final_url = target;
            return { std::move(response), "" };
        };
        hooks.navigate = [this](net::Url const& target, std::shared_ptr<net::PostedForm const> const&, bindings::NavigationManner const&) { navigations.push_back(target); };
        hooks.navigated_to_fragment = [this](net::Url const& target, bool) { fragment_navigations.push_back(target); };
        hooks.user_agent = "Mozilla/5.0 TestAgent Sashfold/0.0";
        realm = std::make_unique<bindings::Realm>(*document, *net::parse_url(url), std::move(hooks));
        realm->interpreter().heap().set_stress(true);
        m_html = std::string(html);
    }

    void load()
    {
        html::parse_document_bytes_into(*document, m_html, realm.get());
        realm->document_parsed();
    }

    // A module script the loader can serve, with the type it is served as
    // and, when asked, the CORS header that lets another origin read it.
    void module(std::string const& url, std::string const& source, std::string const& type = "text/javascript", bool cors_open = false)
    {
        net::FetchResponse response;
        response.status = 200;
        response.status_text = "OK";
        response.headers.push_back(net::Header { "Content-Type", type });
        if (cors_open)
            response.headers.push_back(net::Header { "Access-Control-Allow-Origin", "*" });
        response.body.assign(source.begin(), source.end());
        responses[url] = response;
    }

    // Through the realm, as the shell runs script: the microtask checkpoint
    // on the way out, an uncaught error on the console and in the count.
    test::JsRun eval(std::string_view source)
    {
        js::Outcome const outcome = realm->run(source, "<test>");
        test::JsRun run;
        run.ok = outcome.ok;
        run.value = outcome.value;
        if (!outcome.ok)
            run.thrown = realm->interpreter().describe(outcome.value);
        return run;
    }
    double number(std::string_view source)
    {
        test::JsRun const run = eval(source);
        if (!run.ok || !run.value.is_number()) {
            test::fail((run.ok ? "not a number: " : "threw " + run.thrown + " evaluating: ") + std::string(source), __FILE__, __LINE__);
            return 0;
        }
        return run.value.as_number();
    }
    std::string string(std::string_view source)
    {
        test::JsRun const run = eval(source);
        if (!run.ok || !run.value.is_string()) {
            test::fail((run.ok ? "not a string: " : "threw " + run.thrown + " evaluating: ") + std::string(source), __FILE__, __LINE__);
            return "";
        }
        return run.value.as_string()->to_utf8();
    }
    bool boolean(std::string_view source)
    {
        test::JsRun const run = eval(source);
        if (!run.ok || !run.value.is_boolean()) {
            test::fail((run.ok ? "not a boolean: " : "threw " + run.thrown + " evaluating: ") + std::string(source), __FILE__, __LINE__);
            return false;
        }
        return run.value.as_boolean();
    }
    // An expected throw is evaluated on the engine directly, so it is not
    // reported as a page error.
    std::string throws(std::string_view source) { return test::eval_throws(realm->interpreter(), source); }

private:
    std::string m_html;
};

// A page whose scripts must reach the realm's script hooks: the script
// sources by URL are given before load().
std::unique_ptr<Page> loaded(std::string_view html)
{
    auto page = std::make_unique<Page>(html);
    page->load();
    return page;
}

void test_inline_scripts_run_in_document_order()
{
    auto page = loaded(R"HTML(<!DOCTYPE html><p id=a>x</p>
<script>document.getElementById('a').textContent = 'y'; var later = document.getElementById('b');</script>
<p id=b>z</p>)HTML");
    CHECK_EQ(page->string("document.getElementById('a').textContent"), "y");
    CHECK(page->boolean("later === null"));
    CHECK(page->boolean("document.getElementById('b') !== null"));
    CHECK_EQ(page->realm->stats().scripts_run, 1);
    CHECK_EQ(page->realm->stats().scripts_failed, 0);
    CHECK_EQ(page->console, "");
}

// The clock a page reads when its host gives none (performance.now(), event
// time stamps, timers): on a 100 µs grid however finely it is sampled, never
// going back, and still moving.
void test_script_clock_is_coarse()
{
    double const first = bindings::coarse_clock_ms();
    double last = first;
    bool on_grid = true;
    bool monotonic = true;
    auto const until = std::chrono::steady_clock::now() + std::chrono::milliseconds(5);
    while (std::chrono::steady_clock::now() < until) {
        double const t = bindings::coarse_clock_ms();
        double const tenths = t * 10;
        on_grid = on_grid && std::abs(tenths - std::round(tenths)) < 1e-6;
        monotonic = monotonic && t >= last;
        last = t;
    }
    // Read once more now that the five milliseconds are over: a thread
    // that was set aside between its last sample and the loop's end (a
    // loaded machine does that) had sampled only the start.
    double const after = bindings::coarse_clock_ms();
    monotonic = monotonic && after >= last;
    last = after;
    CHECK(on_grid);
    CHECK(monotonic);
    CHECK(last >= first + 4.0); // five milliseconds on: it moved
}

void test_wrapper_identity_and_expandos_survive_collection()
{
    auto page = loaded("<!DOCTYPE html><div id=d><span></span></div>");
    CHECK(page->boolean("document.body === document.body"));
    CHECK(page->boolean("document.getElementById('d') === document.body.firstChild"));
    CHECK(page->boolean("document.documentElement === document.body.parentNode"));
    // An expando on a connected element lives as long as the element is
    // in the tree, whatever the script still references (ADR 0001 §2).
    page->eval("document.body.firstChild.mark = 42; var junk = []; for (var i = 0; i < 40; i++) junk.push({ i: i, s: 'x' + i });");
    CHECK_EQ(page->number("document.getElementById('d').mark"), 42);
    // A detached subtree lives while a wrapper into it is reachable.
    page->eval("var t = document.createElement('div'); var s = document.createElement('span'); t.appendChild(s); s.tag = 7; for (var j = 0; j < 40; j++) junk.push([j]);");
    CHECK_EQ(page->number("t.firstChild.tag"), 7);
    CHECK(page->boolean("t.firstChild === s"));
    CHECK(page->boolean("!t.isConnected && document.body.isConnected"));
    CHECK(page->boolean("document.body.firstChild instanceof HTMLDivElement"));
    CHECK(page->boolean("document.body.firstChild instanceof HTMLElement && document.body.firstChild instanceof Element && document.body.firstChild instanceof Node && document.body.firstChild instanceof EventTarget"));
    CHECK(page->boolean("document instanceof Document && document instanceof HTMLDocument"));
    CHECK_EQ(page->string("Object.prototype.toString.call(document.body)"), "[object HTMLBodyElement]");
    // An HTML document is an HTMLDocument, an XML one an XMLDocument, and
    // `new Document()` a Document: three interfaces, one chain.
    CHECK_EQ(page->string("Object.prototype.toString.call(document)"), "[object HTMLDocument]");
    CHECK(page->boolean("Object.getPrototypeOf(HTMLDocument.prototype) === Document.prototype && Object.getPrototypeOf(XMLDocument.prototype) === Document.prototype"));
    CHECK(page->boolean("Object.getPrototypeOf(new Document()) === Document.prototype && !(new Document() instanceof XMLDocument) && !(new Document() instanceof HTMLDocument)"));
    CHECK(page->boolean("document.implementation.createHTMLDocument('') instanceof HTMLDocument && document.implementation.createDocument(null, 'r') instanceof XMLDocument && new DOMParser().parseFromString('<r/>', 'text/xml') instanceof XMLDocument"));
    CHECK(page->throws("new HTMLDocument()").starts_with("TypeError"));
    // HTML's GlobalEventHandlers belong to the HTML, SVG and MathML element
    // interfaces, the document and the window — not to Element, which has
    // the Fullscreen pair of its own; the window's own set is forwarded by
    // the body (HTML §8.1.8.2).
    CHECK(page->boolean("'onclick' in HTMLElement.prototype && !Element.prototype.hasOwnProperty('onclick') && Object.getOwnPropertyDescriptor(HTMLElement.prototype, 'onclick').enumerable"));
    CHECK(page->boolean("document.createElementNS('http://www.w3.org/2000/svg', 'svg').onclick === null && document.createElementNS('http://www.w3.org/1998/Math/MathML', 'math') instanceof MathMLElement && 'onload' in MathMLElement.prototype"));
    CHECK(page->boolean("Element.prototype.hasOwnProperty('onfullscreenchange') && Document.prototype.hasOwnProperty('onreadystatechange') && Document.prototype.hasOwnProperty('onclick') && !('onfocusin' in document) && !('ontouchstart' in window) && !('onreadystatechange' in HTMLElement.prototype)"));
    CHECK(page->boolean("window.hasOwnProperty('onhashchange') && !('onhashchange' in HTMLElement.prototype) && HTMLBodyElement.prototype.hasOwnProperty('onhashchange') && HTMLFrameSetElement.prototype.hasOwnProperty('onunload')"));
    // Any body or frameset whose node document is the active one forwards;
    // one in a document without a window answers null and takes nothing.
    page->eval("var bf = function () {}; document.body.onhashchange = bf; var bf2 = function () {}; var otherBody = document.createElement('body'); otherBody.onload = bf2; var windowless = document.implementation.createHTMLDocument('').body; windowless.onload = bf;");
    CHECK(page->boolean("window.onhashchange === bf && document.body.onhashchange === bf && window.onload === bf2 && otherBody.onload === bf2 && windowless.onload === null"));
    page->eval("otherBody.setAttribute('onresize', 'window.resized = 1'); var fromAttribute = typeof window.onresize === 'function' && window.onresize === otherBody.onresize; otherBody.removeAttribute('onresize');");
    CHECK(page->boolean("fromAttribute && window.onresize === null && otherBody.onresize === null"));
    CHECK(page->boolean("'onslotchange' in ShadowRoot.prototype && 'onencrypted' in HTMLMediaElement.prototype && 'onenterpictureinpicture' in HTMLVideoElement.prototype && 'onchange' in Screen.prototype"));
    // Shapes against the standard: a DOMRect over DOMRectReadOnly with its
    // numbers behind accessors, NodeFilter a bare function of constants, the
    // table's parts, a select's length and a link's URL parts settable, the
    // HTMLOrSVGElement members on SVG and MathML elements.
    CHECK(page->boolean("Object.getPrototypeOf(DOMRect.prototype) === DOMRectReadOnly.prototype && new DOMRectReadOnly(1, 2, 3, 4).right === 4 && !Object.getOwnPropertyDescriptor(DOMRectReadOnly.prototype, 'x').set && !!Object.getOwnPropertyDescriptor(DOMRect.prototype, 'x').set"));
    page->eval("var r = DOMRect.fromRect({ x: 5, width: -2 }); r.y = 7;");
    CHECK(page->boolean("r.x === 5 && r.y === 7 && r.width === -2 && r.left === 3 && r.right === 5 && JSON.stringify(r) === JSON.stringify({ x: 5, y: 7, width: -2, height: 0, top: 7, right: 5, bottom: 7, left: 3 }) && !document.body.getBoundingClientRect().hasOwnProperty('x') && DOMRectReadOnly.fromRect() instanceof DOMRectReadOnly"));
    CHECK(page->boolean("typeof NodeFilter === 'function' && NodeFilter.prototype === undefined && NodeFilter.SHOW_ELEMENT === 1 && (function () { try { new NodeFilter(); return false; } catch (e) { return e instanceof TypeError; } })()"));
    page->eval("var tbl = document.createElement('table'); tbl.innerHTML = '<tbody><tr><td>1</td></tr></tbody>'; var th = document.createElement('thead'); tbl.tHead = th; var cap = document.createElement('caption'); tbl.caption = cap; var tf = document.createElement('tfoot'); tbl.tFoot = tf; var threw = false; try { tbl.tHead = document.createElement('div'); } catch (e) { threw = e.name === 'HierarchyRequestError'; }");
    CHECK(page->boolean("tbl.firstChild === cap && tbl.childNodes[1] === th && tbl.lastChild === tf && threw && (tbl.caption = null, tbl.caption === null && tbl.firstChild === th)"));
    page->eval("var sel = document.createElement('select'); sel.length = 3; var grew = sel.length; sel.length = 1;");
    CHECK(page->boolean("grew === 3 && sel.length === 1 && sel.options[0].tagName === 'OPTION'"));
    page->eval("var a = document.createElement('a'); a.href = 'https://example.test/path?q=1#h'; a.search = 'x=2'; a.hash = 'frag'; a.pathname = 'other'; a.port = '8443';");
    CHECK_EQ(page->string("a.getAttribute('href')"), "https://example.test:8443/other?x=2#frag");
    // The setters follow the URL standard's state overrides: a special
    // scheme cannot become a plain one, a port takes its leading digits, a
    // hostname refuses a port, a host that is no host changes nothing, and
    // an opaque path has no host to set.
    page->eval("var u = new URL('https://example.net/path?q=1#h'); u.protocol = 'b'; var keptSpecial = u.href === 'https://example.net/path?q=1#h'; u.port = '8080abc'; u.hostname = 'example.com:9'; u.host = 'x@x';");
    CHECK(page->boolean("keptSpecial && u.port === '8080' && u.hostname === 'example.net' && u.host === 'example.net:8080'"));
    page->eval("var d = new URL('data:text/plain,Stuff'); d.host = 'example.net'; d.search = 'a#b'; d.hash = '';");
    CHECK_EQ(page->string("d.href"), "data:text/plain,Stuff?a%23b");
    // The objects a page reads off the window and the document are
    // instances of their interfaces, the same object each time, and
    // EventTargets where the standard says so.
    CHECK(page->boolean("performance instanceof Performance && performance instanceof EventTarget && Object.prototype.toString.call(performance) === '[object Performance]' && performance.timing === performance.timing && performance.timing instanceof PerformanceTiming && performance.navigation.type === 0 && PerformanceNavigation.TYPE_RELOAD === 1 && performance.eventCounts.size === 0 && Array.from(performance.eventCounts).length === 0 && typeof performance.now() === 'number' && 'onresourcetimingbufferfull' in performance"));
    CHECK(page->boolean("crypto instanceof Crypto && crypto.subtle instanceof SubtleCrypto && crypto.subtle === crypto.subtle && typeof crypto.randomUUID() === 'string' && !crypto.hasOwnProperty('subtle')"));
    CHECK(page->boolean("screen instanceof Screen && screen instanceof EventTarget && screen.orientation instanceof ScreenOrientation && screen.orientation === screen.orientation && typeof screen.orientation.type === 'string' && 'onchange' in screen.orientation"));
    CHECK(page->boolean("visualViewport instanceof VisualViewport && visualViewport === visualViewport && typeof visualViewport.width === 'number' && 'onresize' in visualViewport"));
    CHECK(page->boolean("document.fonts instanceof FontFaceSet && document.fonts === document.fonts && document.fonts.size === 0 && Array.from(document.fonts).length === 0 && document.fonts.check('12px x') === true && 'onloadingdone' in document.fonts && document.timeline instanceof DocumentTimeline && document.timeline instanceof AnimationTimeline && document.timeline === document.timeline && typeof document.timeline.currentTime === 'number' && new DocumentTimeline() instanceof DocumentTimeline"));
    CHECK(page->boolean("!('getElementsByTagName' in DocumentFragment.prototype) && 'getElementsByTagName' in Element.prototype && 'getElementsByTagName' in Document.prototype && !('takeRecords' in ResizeObserver.prototype) && !('labels' in HTMLFieldSetElement.prototype) && 'labels' in HTMLInputElement.prototype && !('contentWindow' in HTMLEmbedElement.prototype) && !('position' in HTMLMeterElement.prototype) && 'position' in HTMLProgressElement.prototype && !('data' in HTMLEmbedElement.prototype)"));
    CHECK(page->boolean("typeof document.createElementNS('http://www.w3.org/2000/svg', 'rect').tabIndex === 'number' && typeof document.createElementNS('http://www.w3.org/1998/Math/MathML', 'mi').focus === 'function' && 'style' in MathMLElement.prototype && 'dataset' in SVGElement.prototype"));
    page->eval("var svgRoot = document.createElementNS('http://www.w3.org/2000/svg', 'svg'); var svgRect = document.createElementNS('http://www.w3.org/2000/svg', 'rect'); svgRoot.appendChild(svgRect); document.designMode = 'ON';");
    CHECK(page->boolean("svgRect.ownerSVGElement === svgRoot && svgRoot.ownerSVGElement === null && document.designMode === 'on' && typeof Object.getOwnPropertyDescriptor(PerformanceObserver, 'supportedEntryTypes').get === 'function' && !('msMatchesSelector' in Element.prototype) && !HTMLInputElement.prototype.hasOwnProperty('autofocus') && HTMLElement.prototype.hasOwnProperty('autofocus')"));
}

void test_tree_mutation_and_serialization()
{
    auto page = loaded("<!DOCTYPE html><body><ul id=list><li>one</li></ul></body>");
    std::uint64_t const before = page->realm->mutation_count();
    page->eval(R"JS(
        var list = document.getElementById('list');
        var li = document.createElement('li');
        li.textContent = 'two';
        list.appendChild(li);
        var first = document.createElement('li');
        first.innerHTML = '<b>zero</b> &amp; <i>more</i>';
        list.insertBefore(first, list.firstChild);
    )JS");
    CHECK(page->realm->mutation_count() > before);
    CHECK_EQ(page->string("list.innerHTML"), "<li><b>zero</b> &amp; <i>more</i></li><li>one</li><li>two</li>");
    CHECK_EQ(page->string("list.outerHTML"), "<ul id=\"list\"><li><b>zero</b> &amp; <i>more</i></li><li>one</li><li>two</li></ul>");
    CHECK_EQ(page->number("list.children.length"), 3);
    CHECK_EQ(page->number("list.childNodes.length"), 3);
    CHECK_EQ(page->string("list.firstElementChild.textContent"), "zero & more");
    CHECK_EQ(page->string("list.lastChild.previousSibling.nodeName"), "LI");
    CHECK_EQ(page->string("list.tagName + '/' + list.localName + '/' + list.nodeType"), "UL/ul/1");
    CHECK_EQ(page->string("list.firstChild.firstChild.nodeName + list.firstChild.childNodes[1].nodeType"), "B3");
    page->eval("var removed = list.removeChild(list.lastChild);");
    CHECK_EQ(page->number("list.children.length"), 2);
    CHECK(page->boolean("removed.parentNode === null && removed === li"));
    page->eval("list.replaceChild(removed, list.firstChild);");
    CHECK_EQ(page->string("list.textContent"), "twoone");
    page->eval("var clone = list.cloneNode(true); clone.firstChild.textContent = 'changed';");
    CHECK_EQ(page->string("list.firstChild.textContent"), "two");
    CHECK_EQ(page->string("clone.firstChild.textContent"), "changed");
    CHECK(page->boolean("list.cloneNode(false).childNodes.length === 0"));
    page->eval("list.textContent = 'flat';");
    CHECK_EQ(page->string("list.innerHTML"), "flat");
    CHECK_EQ(page->number("list.childNodes.length"), 1);
    page->eval("list.innerHTML = '';");
    CHECK_EQ(page->number("list.childNodes.length"), 0);
    page->eval("list.insertAdjacentHTML('beforeend', '<li>a</li>'); list.insertAdjacentHTML('afterbegin', '<li>b</li>'); list.insertAdjacentHTML('beforebegin', '<p>p</p>');");
    CHECK_EQ(page->string("list.textContent"), "ba");
    CHECK_EQ(page->string("list.previousSibling.textContent"), "p");
    page->eval("list.append('text', document.createElement('li')); list.prepend(document.createElement('li'));");
    CHECK_EQ(page->number("list.childNodes.length"), 5);
    CHECK_EQ(page->string("list.childNodes[3].nodeName"), "#text");
    page->eval("var frag = document.createDocumentFragment(); frag.appendChild(document.createElement('em')); frag.appendChild(document.createElement('strong')); list.appendChild(frag);");
    CHECK_EQ(page->number("frag.childNodes.length"), 0);
    CHECK_EQ(page->string("list.lastChild.nodeName"), "STRONG");
    CHECK_EQ(page->string("list.lastChild.previousSibling.nodeName"), "EM");
    // Hierarchy checks.
    CHECK(page->throws("list.appendChild(document.body)").starts_with("HierarchyRequestError"));
    CHECK(page->throws("list.removeChild(document.body)").starts_with("NotFoundError"));
    CHECK(page->throws("list.appendChild(document)").starts_with("HierarchyRequestError"));
    CHECK(page->boolean("document.body.contains(list) && !list.contains(document.body) && list.contains(list)"));
    CHECK_EQ(page->number("document.body.compareDocumentPosition(list)"), 20);
    CHECK_EQ(page->number("list.compareDocumentPosition(document.body)"), 10);
    CHECK_EQ(page->number("list.previousSibling.compareDocumentPosition(list)"), 4);
    // Nodes in two trees are disconnected, one preceding the other and that
    // one following it.
    CHECK(page->boolean("(() => { const a = document.createElement('a'), b = document.createElement('b');"
                        " const there = a.compareDocumentPosition(b), back = b.compareDocumentPosition(a);"
                        " return (there & 33) === 33 && (back & 33) === 33 && ((there & 6) === 2 ? (back & 6) === 4 : (there & 6) === 4 && (back & 6) === 2); })()"));
    // Text nodes.
    page->eval("var text = document.createTextNode('hello world'); document.body.appendChild(text);");
    CHECK_EQ(page->number("text.length"), 11);
    CHECK_EQ(page->string("text.substringData(6, 5)"), "world");
    page->eval("text.data = 'ab'; text.appendData('cd'); var rest = text.splitText(2);");
    CHECK_EQ(page->string("text.data + '|' + rest.data + '|' + text.wholeText"), "ab|cd|abcd");
    CHECK_EQ(page->string("document.body.lastChild.nodeValue"), "cd");
    CHECK(page->boolean("text instanceof Text && text instanceof CharacterData && text.nodeType === Node.TEXT_NODE"));
    page->eval("rest.remove(); text.before(document.createComment('c'));");
    CHECK_EQ(page->string("text.previousSibling.nodeName + text.previousSibling.data"), "#commentc");
    CHECK_EQ(page->console, "");
}

void test_cdata_sections_and_processing_instructions()
{
    auto page = loaded("<body><p id=p></p></body>");
    CHECK(page->boolean("document.createComment('x').nodeType === Node.COMMENT_NODE"));
    // A CDATA section is a Text node an XML document makes; an HTML document
    // refuses to.
    CHECK(page->throws("document.createCDATASection('x')").starts_with("NotSupportedError"));
    CHECK(page->throws("document.implementation.createHTMLDocument('').createCDATASection('x')").starts_with("NotSupportedError"));
    CHECK(page->throws("new Document().createCDATASection('a]]>b')").starts_with("InvalidCharacterError"));
    CHECK(page->boolean("(() => { const c = new Document().createCDATASection('12'); return c instanceof CDATASection && c instanceof Text"
                        " && c.nodeType === Node.CDATA_SECTION_NODE && c.nodeName === '#cdata-section' && c.data === '12' && c.length === 2; })()"));
    // The range tests' setup, word for word.
    CHECK(page->boolean("(() => { const p = document.getElementById('p'); const x = new Document();"
                        " p.appendChild(x.createCDATASection('1234')); p.appendChild(x.createCDATASection('5678')); p.append('9012');"
                        " return p.childNodes.length === 3 && p.firstChild.nodeType === 4 && p.firstChild.ownerDocument === document"
                        " && p.textContent === '123456789012'; })()"));
    // normalize() folds only exclusive Text nodes; wholeText takes CDATA too.
    CHECK(page->boolean("(() => { const d = document.createElement('div'); d.append('a'); d.appendChild(new Document().createCDATASection('b'));"
                        " d.append('c', 'd'); d.normalize(); return d.childNodes.length === 3 && d.lastChild.data === 'cd'"
                        " && d.firstChild.wholeText === 'abcd'; })()"));
    CHECK(page->boolean("(() => { const c = new Document().createCDATASection('z'); const k = c.cloneNode();"
                        " const d = document.createElement('div'); d.appendChild(c);"
                        " return k instanceof CDATASection && k.data === 'z' && d.cloneNode(true).firstChild.nodeType === 4; })()"));
    CHECK(page->boolean("(() => { const d = document.createElement('div'); const c = new Document().createCDATASection('abcd'); d.appendChild(c);"
                        " const r = c.splitText(2); return r instanceof CDATASection && d.childNodes.length === 2 && r.data === 'cd'; })()"));
    CHECK(page->boolean("!document.createTextNode('a').isEqualNode(new Document().createCDATASection('a'))"));
    // Documents made by script: new Document() and createDocument() are XML
    // documents, and createDocument() inserts its doctype and element.
    CHECK(page->boolean("(() => { const dt = document.implementation.createDocumentType('qorflesnorf', 'abcde', 'x');"
                        " const x = document.implementation.createDocument(null, null, dt);"
                        " return x.doctype === dt && dt.ownerDocument === x && x.documentElement === null && x.childNodes.length === 1"
                        " && x.contentType === 'application/xml' && new Document().contentType === 'application/xml'; })()"));
    CHECK(page->boolean("(() => { const y = document.implementation.createDocument('http://www.w3.org/2000/svg', 'svg', null);"
                        " return y.documentElement.localName === 'svg' && y.documentElement.namespaceURI === 'http://www.w3.org/2000/svg'"
                        " && y.contentType === 'image/svg+xml' && y.createCDATASection('a').nodeType === 4; })()"));
    CHECK(page->boolean("new DOMParser().parseFromString('<root></root>', 'application/xml').createCDATASection('a').nodeType === 4"));
    // Processing instructions.
    CHECK(page->boolean("(() => { const pi = document.createProcessingInstruction('xml-stylesheet', 'href=\"a.css\"');"
                        " return pi instanceof ProcessingInstruction && pi instanceof CharacterData && pi.nodeType === Node.PROCESSING_INSTRUCTION_NODE"
                        " && pi.nodeName === 'xml-stylesheet' && pi.target === 'xml-stylesheet' && pi.data === 'href=\"a.css\"'"
                        " && pi.nodeValue === pi.data && pi.textContent === pi.data && pi.ownerDocument === document; })()"));
    CHECK(page->throws("document.createProcessingInstruction('A', '?>')").starts_with("InvalidCharacterError"));
    CHECK(page->boolean("['\\u00B7A', '\\u00D7A', 'A\\u00D7', '\\\\A', '\\f', 0, '0'].every(t => {"
                        " try { document.createProcessingInstruction(t, 'x'); return false; } catch (e) { return e.name === 'InvalidCharacterError'; } })"));
    CHECK(page->boolean("['xml:fail', 'A\\u00B7A', 'a0'].every(t => document.createProcessingInstruction(t, 'x').target === t)"));
    CHECK(page->boolean("(() => { const pi = document.createProcessingInstruction('t', 'abc'); pi.appendData('d'); pi.deleteData(0, 1);"
                        " const d = document.createElement('div'); d.appendChild(pi);"
                        " return pi.data === 'bcd' && pi.length === 3 && d.textContent === '' && d.innerHTML === '<?t bcd>'"
                        " && pi.cloneNode().target === 't' && d.cloneNode(true).firstChild.data === 'bcd'"
                        " && pi.isEqualNode(pi.cloneNode()) && !pi.isEqualNode(document.createProcessingInstruction('u', 'bcd')); })()"));
}

void test_ranges()
{
    auto page = loaded("<body><div id=d><p id=a>Hello</p><p id=b>World</p></div></body>");
    CHECK(page->boolean("typeof document.createElement === 'function'"));
    // A new range is collapsed at the start of its document.
    CHECK(page->boolean("(() => { const r = document.createRange(); return r instanceof Range && r instanceof AbstractRange"
                        " && r.startContainer === document && r.startOffset === 0 && r.collapsed && r.commonAncestorContainer === document"
                        " && new Range().endContainer === document; })()"));
    // An end set before the start takes the start with it; a doctype or an
    // offset past the node's length is refused.
    CHECK(page->boolean("(() => { const r = document.createRange(); const a = document.getElementById('a').firstChild; r.setStart(a, 1); r.setEnd(a, 4);"
                        " const set = r.toString() === 'ell' && !r.collapsed; r.setEnd(a, 0); return set && r.startOffset === 0 && r.collapsed; })()"));
    CHECK(page->throws("document.createRange().setStart(document.getElementById('a').firstChild, 6)").starts_with("IndexSizeError"));
    CHECK(page->throws("document.createRange().setStart(document.implementation.createDocumentType('html', '', ''), 0)").starts_with("InvalidNodeTypeError"));
    // Comparing points with the range.
    CHECK(page->boolean("(() => { const d = document.getElementById('d'); const b = document.getElementById('b'); const r = document.createRange();"
                        " r.selectNodeContents(b); return r.comparePoint(d, 0) === -1 && r.comparePoint(b.firstChild, 2) === 0 && r.comparePoint(d, 2) === 1"
                        " && r.isPointInRange(b, 1) && !r.isPointInRange(d, 0) && r.intersectsNode(d) && !r.intersectsNode(document.getElementById('a'))"
                        " && r.compareBoundaryPoints(Range.START_TO_END, r) === 1; })()"));
    // A live range follows the tree: an insertion before its boundary moves
    // it, deleted data pulls its offsets back, a removed container collapses
    // it onto the parent.
    CHECK(page->boolean("(() => { const d = document.getElementById('d'); const r = document.createRange(); r.setStart(d, 1); r.setEnd(d, 2);"
                        " d.insertBefore(document.createElement('hr'), d.firstChild); const moved = r.startOffset === 2 && r.endOffset === 3;"
                        " const b = document.getElementById('b'); const inner = document.createRange(); inner.setStart(b.firstChild, 2); inner.setEnd(b.firstChild, 5);"
                        " b.firstChild.deleteData(0, 3); const pulled = inner.startOffset === 0 && inner.endOffset === 2;"
                        " b.remove(); return moved && pulled && inner.startContainer === d && inner.startOffset === 2 && inner.collapsed && r.endOffset === 2; })()"));
    // splitText carries the range to the new node, normalize() back.
    CHECK(page->boolean("(() => { const p = document.createElement('p'); p.textContent = 'abcdef'; const t = p.firstChild; const r = document.createRange();"
                        " r.setStart(t, 4); r.setEnd(p, 1); const rest = t.splitText(2);"
                        " const split = r.startContainer === rest && r.startOffset === 2 && r.endContainer === p && r.endOffset === 2;"
                        " p.normalize(); return split && r.startContainer === t && r.startOffset === 4 && r.endContainer === p && r.endOffset === 1"
                        " && p.childNodes.length === 1; })()"));
    // Contents cloned, extracted, inserted into and surrounded.
    CHECK(page->boolean("(() => { const p = document.createElement('p'); p.innerHTML = 'one <b>two</b> three'; const r = document.createRange();"
                        " r.setStart(p.firstChild, 2); r.setEnd(p.lastChild, 3); const clone = r.cloneContents();"
                        " const cloned = clone.childNodes.length === 3 && clone.firstChild.data === 'e ' && clone.childNodes[1].outerHTML === '<b>two</b>'"
                        " && clone.lastChild.data === ' th' && p.innerHTML === 'one <b>two</b> three';"
                        " const extracted = r.extractContents(); return cloned && extracted.textContent === 'e two th' && p.innerHTML === 'onree'"
                        " && r.collapsed && r.startContainer === p && r.startOffset === 1; })()"));
    CHECK(page->boolean("(() => { const p = document.createElement('p'); p.textContent = 'abcd'; const r = document.createRange(); r.setStart(p.firstChild, 2);"
                        " r.collapse(true); r.insertNode(document.createElement('i'));"
                        " const inserted = p.innerHTML === 'ab<i></i>cd' && r.startContainer === p.firstChild && r.startOffset === 2 && r.endContainer === p && r.endOffset === 2;"
                        " const s = document.createRange(); s.selectNodeContents(p.lastChild); s.surroundContents(document.createElement('u'));"
                        " return inserted && p.innerHTML === 'ab<i></i><u>cd</u>' && s.startContainer === p && s.startOffset === 3 && s.endOffset === 4; })()"));
    // A replacement refused leaves the tree, and so the range, as it was.
    CHECK(page->boolean("(() => { const p = document.createElement('p'); p.textContent = 'x'; const r = document.createRange(); r.selectNodeContents(p);"
                        " try { p.replaceChild(p, p.firstChild); } catch (e) { if (e.name !== 'HierarchyRequestError') return false; }"
                        " return p.childNodes.length === 1 && r.endOffset === 1; })()"));
    // A static range checks only the node types.
    CHECK(page->boolean("(() => { const a = document.getElementById('a'); const s = new StaticRange({ startContainer: a, startOffset: 7, endContainer: document, endOffset: 0 });"
                        " return s instanceof AbstractRange && !(s instanceof Range) && s.startContainer === a && s.startOffset === 7 && !s.collapsed; })()"));
    CHECK(page->throws("new StaticRange({ startContainer: document.implementation.createDocumentType('x', '', ''), startOffset: 0, endContainer: document, endOffset: 0 })")
              .starts_with("InvalidNodeTypeError"));
    // A contextual fragment's scripts run once inserted.
    CHECK(page->boolean("(() => { const r = document.createRange(); r.selectNodeContents(document.getElementById('d'));"
                        " const f = r.createContextualFragment('<span>x</span>y<script>window.ran = 1<\\/script>'); const parsed = f instanceof DocumentFragment"
                        " && f.firstChild.localName === 'span' && f.textContent === 'xywindow.ran = 1'; document.body.appendChild(f); return parsed && window.ran === 1; })()"));
    // A range keeps its boundary nodes' wrappers, expandos and all.
    page->eval("window.kept = document.createRange(); kept.selectNodeContents(document.createElement('q')); kept.startContainer.mark = 5;");
    CHECK(page->boolean("(() => { for (let i = 0; i < 50; i++) ({ i }); return kept.startContainer.mark === 5 && kept.startContainer.localName === 'q'; })()"));
    CHECK_EQ(page->console, "");
}

// A range into a frame's document outlives the frame: the document goes when
// the iframe is removed, and every range holding its nodes lets go of both
// boundaries, a static range reaching into the page too.
void test_a_range_outlives_its_frames_document()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        answer.url = *net::parse_url("about:srcdoc");
        answer.origin = base;
        answer.srcdoc = true;
        if (policy)
            answer.policy = *policy;
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<iframe id=f srcdoc="<p id=p>inside</p>"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    page->eval("(() => { const inner = document.getElementById('f').contentDocument; window.r = inner.createRange();"
               " r.selectNodeContents(inner.getElementById('p').firstChild);"
               " window.s = new StaticRange({ startContainer: inner.body, startOffset: 0, endContainer: document.body, endOffset: 0 }); })()");
    CHECK(page->boolean("r.toString() === 'inside' && s.startContainer.localName === 'body' && s.endContainer === document.body"));
    page->eval("document.getElementById('f').remove();");
    CHECK(page->boolean("(() => { for (let i = 0; i < 50; i++) ({ i }); return r.startContainer === null && r.endContainer === null && r.collapsed"
                        " && r.toString() === '' && s.startContainer === null && s.endContainer === null; })()"));
    CHECK(page->boolean("(() => { r.setStart(document.body, 0); return r.startContainer === document.body && r.endContainer === document.body; })()"));
    CHECK_EQ(page->console, "");
    page.reset();
}

void test_selectors_and_collections()
{
    auto page = loaded(R"HTML(<!DOCTYPE html><div class="a b" id=x data-role="menu"><p class=a>1</p><p>2</p><span class=b>3</span></div>)HTML");
    CHECK_EQ(page->number("document.querySelectorAll('.a').length"), 2);
    CHECK_EQ(page->string("document.querySelector('#x > p:nth-child(2)').textContent"), "2");
    CHECK_EQ(page->string("document.querySelector('[data-role=menu] span').textContent"), "3");
    CHECK(page->boolean("document.querySelector('.missing') === null"));
    CHECK_EQ(page->number("document.getElementsByClassName('a').length"), 2);
    CHECK_EQ(page->number("document.getElementsByClassName('a b').length"), 1);
    CHECK_EQ(page->number("document.getElementsByTagName('p').length"), 2);
    CHECK_EQ(page->number("document.getElementsByTagName('*').length"), 7);
    CHECK_EQ(page->string("document.getElementsByTagName('P').item(1).textContent"), "2");
    CHECK(page->boolean("document.getElementsByTagName('p').item(5) === null"));
    CHECK(page->boolean("document.querySelector('span').matches('.b') && !document.querySelector('span').matches('p')"));
    CHECK(page->boolean("document.querySelector('span').closest('#x') === document.getElementById('x')"));
    CHECK(page->boolean("document.querySelector('span').closest('.nothing') === null"));
    CHECK(page->boolean("Array.isArray(document.querySelectorAll('p')) && typeof document.querySelectorAll('p').forEach === 'function'"));
    CHECK_EQ(page->string("Array.prototype.map.call(document.querySelectorAll('p'), function (p) { return p.textContent; }).join(',')"), "1,2");
    CHECK(page->boolean("document.querySelectorAll('p') instanceof NodeList && document.getElementsByTagName('p') instanceof HTMLCollection"));
    std::string const thrown = page->throws("document.querySelector('p[')");
    CHECK(thrown.starts_with("SyntaxError"));
    CHECK(page->boolean("(function () { try { document.querySelector('p['); } catch (e) { return e instanceof DOMException && e instanceof Error && e.name === 'SyntaxError' && e.code === 12; } })()"));
    CHECK(page->boolean("document.getElementById('x').getElementsByTagName('p').namedItem('nope') === null"));
    CHECK_EQ(page->number("document.getElementById('x').querySelectorAll('.a').length"), 1);
    // document.all (HTML's "all exotic object"): a real HTMLCollection of
    // every element, but wearing [[IsHTMLDDA]] (Annex B.3.7) so it reads as
    // undefined everywhere except a direct reference to it — the guard a
    // page takes to be sure a value is genuinely absent, `x !== document.all`,
    // must not itself be fooled into treating undefined as "present".
    CHECK_EQ(page->number("document.all.length"), 7);
    CHECK(page->boolean("document.all instanceof HTMLCollection"));
    CHECK_EQ(page->string("typeof document.all"), "undefined");
    CHECK(page->boolean("document.all == null && document.all == undefined"));
    CHECK(page->boolean("document.all !== null && document.all !== undefined"));
    CHECK(page->boolean("!document.all"));
    CHECK(page->boolean("(function (f) { return !f && f !== document.all; })(undefined) === true"));
    CHECK(page->boolean("(function () { var all = document.all; return !all && all !== all; })() === false"));
    CHECK_EQ(page->console, "");
}

void test_attributes_classlist_style_dataset()
{
    auto page = loaded(R"HTML(<!DOCTYPE html><div id=d class="one two" data-user-id="7" hidden title=T style="color: red; margin-top: 4px"></div>)HTML");
    page->eval("var d = document.getElementById('d');");
    CHECK_EQ(page->string("d.className"), "one two");
    CHECK_EQ(page->number("d.classList.length"), 2);
    CHECK(page->boolean("d.classList.contains('two') && !d.classList.contains('three')"));
    page->eval("d.classList.add('three', 'one'); d.classList.remove('two');");
    CHECK_EQ(page->string("d.getAttribute('class')"), "one three");
    CHECK(page->boolean("d.classList.toggle('four') === true && d.classList.toggle('four') === false && d.classList.toggle('five', true) === true && d.classList.toggle('five', true) === true"));
    CHECK_EQ(page->string("d.classList.value"), "one three five");
    CHECK_EQ(page->string("d.classList[0] + d.classList.item(2)"), "onefive");
    CHECK(page->boolean("d.classList.replace('one', 'uno') && d.className === 'uno three five'"));
    CHECK(page->throws("d.classList.add('')").starts_with("SyntaxError"));
    CHECK(page->throws("d.classList.add('a b')").starts_with("InvalidCharacterError"));
    // Attributes.
    CHECK(page->boolean("d.hasAttribute('hidden') && d.hidden === true"));
    page->eval("d.hidden = false; d.setAttribute('Title', 'new'); d.setAttribute('aria-label', 'L');");
    CHECK(page->boolean("!d.hasAttribute('hidden') && d.title === 'new' && d.getAttribute('title') === 'new'"));
    CHECK_EQ(page->number("d.attributes.length"), 6);
    CHECK_EQ(page->string("d.getAttributeNames().join()"), "id,class,data-user-id,title,style,aria-label");
    CHECK_EQ(page->string("d.attributes[0].name + '=' + d.attributes[0].value"), "id=d");
    CHECK_EQ(page->string("d.attributes.getNamedItem('title').value"), "new");
    CHECK(page->boolean("d.toggleAttribute('open') && d.hasAttribute('open') && !d.toggleAttribute('open')"));
    CHECK(page->boolean("d.getAttribute('nope') === null"));
    CHECK(page->throws("d.setAttribute('bad name', 'x')").starts_with("InvalidCharacterError"));
    // Style.
    CHECK_EQ(page->string("d.style.color"), "red");
    CHECK_EQ(page->string("d.style.marginTop"), "4px");
    CHECK_EQ(page->string("d.style.display"), "");
    page->eval("d.style.display = 'none'; d.style.setProperty('background-color', 'blue', 'important'); d.style.marginTop = '';");
    CHECK_EQ(page->string("d.getAttribute('style')"), "color: red; display: none; background-color: blue !important;");
    CHECK_EQ(page->string("d.style.cssText"), "color: red; display: none; background-color: blue !important;");
    CHECK_EQ(page->string("d.style.getPropertyValue('display') + d.style.getPropertyPriority('background-color')"), "noneimportant");
    CHECK_EQ(page->number("d.style.length"), 3);
    CHECK_EQ(page->string("d.style.item(1)"), "display");
    CHECK_EQ(page->string("d.style.removeProperty('color')"), "red");
    page->eval("d.style.cssText = 'width: 10px'; d.style.cssFloat = 'left';");
    CHECK_EQ(page->string("d.getAttribute('style')"), "width: 10px; float: left;");
    CHECK(page->boolean("d.style instanceof CSSStyleDeclaration"));
    // style, classList and relList are [PutForwards]: assigning to one
    // assigns to its cssText or value, and in strict code that must not
    // throw, since a read-only property would.
    page->eval(R"JS("use strict";
        d.style = 'height: 3px';
        d.classList = 'x y';
        var link = document.createElement('a'); link.relList = 'noopener';
        var g = document.createElementNS('http://www.w3.org/2000/svg', 'g'); g.style = 'opacity: 0.5';
    )JS");
    CHECK_EQ(page->string("d.getAttribute('style') + '|' + d.className + '|' + link.rel + '|' + g.getAttribute('style')"),
        "height: 3px;|x y|noopener|opacity: 0.5;");
    // Dataset.
    CHECK_EQ(page->string("d.dataset.userId"), "7");
    page->eval("d.dataset.fooBar = 'baz'; delete d.dataset.userId;");
    CHECK(page->boolean("d.getAttribute('data-foo-bar') === 'baz' && !d.hasAttribute('data-user-id') && d.dataset.userId === undefined"));
    CHECK_EQ(page->string("Object.keys(d.dataset).join()"), "fooBar");
    CHECK_EQ(page->console, "");
}

// The numbers of the CSS Typed OM (css-typed-om-1 §4.3): unit values, the
// math values made of them, their arithmetic, conversion and parsing.
void test_typed_numeric_values()
{
    auto page = loaded(R"HTML(<!DOCTYPE html><div id=d></div>)HTML");
    // Numbers of one unit add to a number; of two units, to a sum.
    CHECK(page->boolean("(() => { const v = CSS.px(10).add(CSS.px(5), CSS.px(2)); return v instanceof CSSUnitValue && v.value === 17 && v.unit === 'px'; })()"));
    CHECK_EQ(page->string("CSS.px(1).add(CSS.percent(2)).toString()"), "calc(1px + 2%)");
    CHECK_EQ(page->string("CSS.px(1).sub(CSS.percent(2)).toString()"), "calc(1px + -2%)");
    CHECK_EQ(page->string("new CSSMathSum(CSS.em(9), new CSSMathNegate(CSS.px(8))).toString()"), "calc(9em - 8px)");
    CHECK_EQ(page->string("CSS.px(2).mul(CSS.s(3)).div(CSS.em(1)).toString()"), "calc(2px * 3s / 1em)");
    CHECK_EQ(page->string("new CSSMathMin(CSS.px(1), new CSSMathSum(CSS.percent(2), CSS.px(3))).toString()"), "min(1px, 2% + 3px)");
    CHECK(page->boolean("(() => { const v = CSS.number(10).mul(CSS.px(5), 2); return v.value === 100 && v.unit === 'px'; })()"));
    // What does not go together is refused: a length and a time do not add,
    // a plain number is not divided by zero, no math value is empty.
    CHECK_EQ(page->string("(() => { try { CSS.px(1).add(CSS.s(1)); return 'no'; } catch (e) { return e.name; } })()"), "TypeError");
    CHECK_EQ(page->string("(() => { try { CSS.number(2).div(0); return 'no'; } catch (e) { return e.name; } })()"), "RangeError");
    CHECK_EQ(page->string("(() => { try { new CSSMathSum(); return 'no'; } catch (e) { return e.name; } })()"), "SyntaxError");
    // The operands are read as an array-like of the values themselves.
    CHECK(page->boolean("(() => { const a = CSS.px(1), s = new CSSMathSum(a, CSS.percent(2)); return s.operator === 'sum' && s.values.length === 2 && s.values[0] === a && s.values === s.values && [...s.values].length === 2; })()"));
    // Types: a length times a length over a time; a percentage resolved
    // against a length says so.
    CHECK_EQ(page->string("JSON.stringify(CSS.px(1).mul(CSS.px(1)).div(CSS.s(1)).type())"), "{\"length\":2,\"time\":-1}");
    CHECK_EQ(page->string("JSON.stringify(CSS.px(1).add(CSS.percent(1)).type())"), "{\"length\":1,\"percentHint\":\"length\"}");
    // Conversion within a compatible set, and to a sum of chosen units.
    CHECK(page->boolean("Math.abs(CSS.in(1).to('cm').value - 2.54) < 1e-9 && CSS.in(1).to('cm').unit === 'cm'"));
    CHECK_EQ(page->string("(() => { try { CSS.px(1).to('s'); return 'no'; } catch (e) { return e.name; } })()"), "TypeError");
    CHECK_EQ(page->string("new CSSMathSum(CSS.cm(1), CSS.mm(10)).toSum('mm', 'cm').toString()"), "calc(20mm + 0cm)");
    CHECK(page->boolean("CSS.px(1).equals(CSS.px(1)) && !CSS.px(1).equals(CSS.px(2)) && !CSS.px(1).equals(CSS.em(1))"));
    // Parsing: a number, or a math function simplified as it is parsed.
    CHECK(page->boolean("(() => { const v = CSSNumericValue.parse(' 25% '); return v instanceof CSSUnitValue && v.value === 25 && v.unit === 'percent'; })()"));
    CHECK_EQ(page->string("CSSNumericValue.parse('calc(1px + 1in)').toString()"), "calc(97px)");
    CHECK_EQ(page->string("CSSNumericValue.parse('calc(9em - 8px + (2 * min(10px, 20%)))').toString()"), "calc(9em - 8px + (2 * min(10px, 20%)))");
    CHECK_EQ(page->string("CSSNumericValue.parse('clamp(10px, 10%, 20px)').constructor.name"), "CSSMathClamp");
    for (char const* bad : { "auto", "1 2", "1xyz", "calc(calc(1px * 2s) + 3%)", "calc(1px +2px)" })
        CHECK_EQ(page->string(std::string("(() => { try { CSSNumericValue.parse('") + bad + "'); return 'no'; } catch (e) { return e.name; } })()"), "SyntaxError");
    CHECK_EQ(page->console, "");
}

void test_css_supports()
{
    // Both CSS.supports forms go through the same <supports-condition>
    // evaluator @supports itself uses: they ask whether the style resolver
    // actually knows the property and accepts the value, not just whether
    // the text parses as some declaration.
    auto page = loaded(R"HTML(<!DOCTYPE html><div id=d></div>)HTML");
    CHECK(page->boolean("CSS.supports('display', 'block')"));
    CHECK(!page->boolean("CSS.supports('totally-not-a-real-property', '42')"));
    CHECK(!page->boolean("CSS.supports('display', 'not-a-real-keyword-xyz')"));
    // font-size is computed in a pass of its own, before the other
    // properties: the probe asks that pass.
    CHECK(page->boolean("CSS.supports('font-size', '12px') && CSS.supports('font-size', 'larger') && CSS.supports('font-size', '150%') && CSS.supports('font-size', 'inherit')"));
    CHECK(!page->boolean("CSS.supports('font-size', 'red') || CSS.supports('font-size', '-3px')"));
    CHECK(page->boolean("CSS.supports('all', 'initial') && CSS.supports('all', 'revert-layer') && !CSS.supports('all', 'red')"));
    // A size is never negative, whatever the probe's copy of the style holds.
    CHECK(page->boolean("!CSS.supports('min-height', '-10%') && !CSS.supports('min-height', '-0.5em') && !CSS.supports('width', '-1px') && CSS.supports('max-width', '5px')"));
    CHECK(page->boolean("CSS.supports('writing-mode', 'horizontal-tb') && CSS.supports('-webkit-box-orient', 'horizontal') && CSS.supports('line-clamp', 'none')"));
    // A value the property does not take changes nothing (CSSOM §6.7.3);
    // a custom property keeps its name's case.
    CHECK_EQ(page->string("(function () { var d = document.createElement('div'); d.style.color = 'red'; d.style.color = 'nonsense'; "
                          "d.style.setProperty('width', '5px'); d.style.setProperty('width', 'red'); d.style.margin = '1px; color: blue'; "
                          "d.style.setProperty('--Mixed', 'x'); return [d.style.color, d.style.width, d.style.margin, d.style.getPropertyValue('--Mixed'), d.style.getPropertyValue('--mixed')].join('|'); })()"),
        "red|5px||x|");
    CHECK(page->boolean("CSS.supports('(display: block)')"));
    CHECK(page->boolean("CSS.supports('display: block')")); // a bare declaration is wrapped in parens
    CHECK(!page->boolean("CSS.supports('totally-not-a-real-property: 42')"));
    CHECK(page->boolean("CSS.supports('not (totally-not-a-real-property: 42)')"));
    CHECK(page->boolean("CSS.supports('(display: block) and (color: red)')"));
    // appearance's initial value is none, so none is found supported only
    // against a baseline that is not none as well.
    CHECK(page->boolean("CSS.supports('appearance', 'none')"));
    CHECK(page->boolean("CSS.supports('-webkit-appearance', 'none')"));
    CHECK(page->boolean("CSS.supports('appearance', 'auto')"));
    CHECK(!page->boolean("CSS.supports('appearance', 'no-such-look')"));
    // The compat keywords are the specification's list; the older
    // push-button and its kind are not on it.
    CHECK(page->boolean("CSS.supports('appearance', 'menulist-button')"));
    CHECK(!page->boolean("CSS.supports('appearance', 'push-button')"));
    CHECK(!page->boolean("CSS.supports('-webkit-appearance', 'square-button')"));
    CHECK(!page->boolean("CSS.supports('(display: block) and (totally-not-a-real-property: 1)')"));
    CHECK(page->boolean("CSS.supports('(display: block) or (totally-not-a-real-property: 1)')"));
    CHECK(page->boolean("CSS.supports('selector(div > span)')"));
    CHECK(!page->boolean("CSS.supports('selector(:not-a-real-pseudo-xyz)')"));
    CHECK(page->boolean("CSS.supports('(--any-custom-prop: this is not even a real value !!)')"));
    // A pseudo-element inside :is()/:where()/:has() is invalid even when it
    // is one settle_pseudo_elements does not lift onto ComplexSelector
    // (::first-line, ::marker, ...): still a pseudo-element among the
    // compound's simples, not a bare compound selector.
    CHECK(!page->boolean("CSS.supports('selector(:is(::first-line))')"));
    // A value equal to the initial one is supported too.
    CHECK(page->boolean("CSS.supports('font-synthesis-weight', 'auto')"));
    CHECK(page->boolean("CSS.supports('font-weight', 'normal')"));
    CHECK(page->boolean("CSS.supports('font-synthesis', 'weight style small-caps position')"));
    CHECK(!page->boolean("CSS.supports('font-synthesis', 'none weight')"));
    // Laid out as CSS Display 3 has it, so claimed.
    CHECK(page->boolean("CSS.supports('display', 'contents')"));
    // var() makes any value of a known property valid until substitution.
    CHECK(page->boolean("CSS.supports('color: something-pointless var(--foo)')"));
    CHECK(page->boolean("CSS.supports('color', 'fn(var(--foo, 1px))')"));
    CHECK(!page->boolean("CSS.supports('color', 'var(foo)')"));
    CHECK(!page->boolean("CSS.supports('not-a-property', 'var(--foo)')"));
    // at-rule() names the rules the engine reads.
    CHECK(page->boolean("CSS.supports('at-rule(@media) and (color: red)')"));
    CHECK(!page->boolean("CSS.supports('not at-rule( @supports )')"));
    CHECK(!page->boolean("CSS.supports('at-rule(@counter-style)')"));
    CHECK_EQ(page->console, "");
}

void test_attribute_names_global_this_and_shadow_root()
{
    auto page = loaded(R"HTML(<!DOCTYPE html><div id=d onfocusin=t data-x=1 item=i></div>)HTML");
    page->eval("var d = document.getElementById('d');");
    // WebIDL's named properties on NamedNodeMap: jQuery 1.x reads `attributes[name].expando`.
    CHECK_EQ(page->string("d.attributes['onfocusin'].value"), "t");
    CHECK_EQ(page->string("d.attributes['data-x'].name"), "data-x");
    CHECK(page->boolean("d.attributes['onfocusin'].expando === undefined"));
    CHECK(page->boolean("d.attributes.nope === undefined"));
    // A prototype name wins over an attribute of that name; nothing is enumerable but the indices.
    CHECK(page->boolean("typeof d.attributes.item === 'function' && d.attributes.length === 4"));
    CHECK_EQ(page->string("Object.keys(d.attributes).join()"), "0,1,2,3");
    // A bare call on the global, or one through a saved reference: undefined `this` is the window.
    page->eval("var hits = 0; addEventListener('ping', function () { hits++; }); dispatchEvent(new Event('ping')); var a = window.addEventListener; a('ping', function () { hits += 10; }); window.dispatchEvent(new Event('ping'));");
    CHECK_EQ(page->number("hits"), 12);
    CHECK(page->throws("EventTarget.prototype.addEventListener.call({}, 'x', function () {})").starts_with("TypeError"));
    // ShadowRoot is an interface only attachShadow makes an object of.
    CHECK(page->boolean("typeof ShadowRoot === 'function' && !(d instanceof ShadowRoot) && Object.getPrototypeOf(ShadowRoot.prototype) === DocumentFragment.prototype"));
    CHECK(page->throws("new ShadowRoot()").starts_with("TypeError"));
    CHECK(page->throws("d.attachShadow({})").starts_with("TypeError"));
    CHECK_EQ(page->console, "");
}

void test_event_dispatch_order_and_flags()
{
    auto page = loaded(R"HTML(<!DOCTYPE html><div id=outer><span id=inner>x</span></div>)HTML");
    page->eval(R"JS(
        var log = [];
        var outer = document.getElementById('outer'), inner = document.getElementById('inner');
        function l(name, capture) { return function (e) { log.push(name + ':' + e.eventPhase + ':' + (e.currentTarget === this)); }; }
        window.addEventListener('ping', l('wc', true), true);
        document.addEventListener('ping', l('dc'), { capture: true });
        outer.addEventListener('ping', l('oc'), true);
        inner.addEventListener('ping', l('ib'));
        inner.addEventListener('ping', l('ic'), true);
        outer.addEventListener('ping', l('ob'));
        document.addEventListener('ping', l('db'));
        window.addEventListener('ping', l('wb'));
        var result = inner.dispatchEvent(new Event('ping', { bubbles: true, cancelable: true }));
    )JS");
    CHECK_EQ(page->string("log.join(' ')"), "wc:1:true dc:1:true oc:1:true ic:2:true ib:2:true ob:3:true db:3:true wb:3:true");
    CHECK(page->boolean("result === true"));
    // A non-bubbling event stops at the target; the capture phase still runs.
    page->eval("log = []; inner.dispatchEvent(new Event('ping'));");
    CHECK_EQ(page->string("log.join(' ')"), "wc:1:true dc:1:true oc:1:true ic:2:true ib:2:true");
    // composedPath() is the event's whole path for every listener on it — a
    // listener on an ancestor reads where the event began from its first
    // entry — fixed when the dispatch begins, and empty after it.
    page->eval(R"JS(
        var paths = [];
        function names(path) { return path.map(function (n) { return n === window ? 'window' : n === document ? 'document' : n.id || n.localName; }).join(','); }
        window.addEventListener('trail', function (e) { paths.push('w:' + names(e.composedPath())); }, true);
        outer.addEventListener('trail', function (e) { paths.push('o:' + names(e.composedPath())); outer.removeChild(inner); });
        inner.addEventListener('trail', function (e) { paths.push('i:' + names(e.composedPath())); });
        document.addEventListener('trail', function (e) { paths.push('d:' + names(e.composedPath())); });
        var trail = new Event('trail', { bubbles: true });
        inner.dispatchEvent(trail);
        outer.appendChild(inner);
    )JS");
    CHECK_EQ(page->string("paths.join(' ')"),
        "w:inner,outer,body,html,document,window i:inner,outer,body,html,document,window o:inner,outer,body,html,document,window "
        "d:inner,outer,body,html,document,window");
    CHECK(page->boolean("trail.composedPath().length === 0 && new Event('x').composedPath().length === 0"));
    // stopPropagation, stopImmediatePropagation, preventDefault, once, removal during dispatch.
    page->eval(R"JS(
        log = [];
        var target = document.createElement('p'); outer.appendChild(target);
        target.addEventListener('go', function (e) { log.push('a'); e.stopPropagation(); e.preventDefault(); });
        target.addEventListener('go', function (e) { log.push('b'); }, { once: true });
        var c = function () { log.push('c'); }; target.addEventListener('go', c);
        target.addEventListener('go', function () { target.removeEventListener('go', c); log.push('d'); });
        target.addEventListener('go', c); // a duplicate registration is ignored
        outer.addEventListener('go', function () { log.push('outer'); });
        var r1 = target.dispatchEvent(new Event('go', { bubbles: true, cancelable: true }));
        var r2 = target.dispatchEvent(new Event('go', { bubbles: true, cancelable: true }));
    )JS");
    CHECK_EQ(page->string("log.join(' ')"), "a b c d a d");
    CHECK(page->boolean("r1 === false && r2 === false"));
    page->eval(R"JS(
        log = [];
        target.addEventListener('stop', function (e) { log.push(1); e.stopImmediatePropagation(); });
        target.addEventListener('stop', function () { log.push(2); });
        target.dispatchEvent(new Event('stop'));
        var ev = new CustomEvent('data', { detail: { n: 5 } });
        var seen;
        target.addEventListener('data', function (e) { seen = e.detail.n + ':' + e.type + ':' + e.isTrusted + ':' + (e.target === target); });
        target.dispatchEvent(ev);
        var handled = { handleEvent: function (e) { log.push('obj:' + (this === handled)); } };
        target.addEventListener('obj', handled);
        target.dispatchEvent(new Event('obj'));
    )JS");
    CHECK_EQ(page->string("log.join(' ')"), "1 obj:true");
    CHECK_EQ(page->string("seen"), "5:data:false:true");
    CHECK(page->throws("target.dispatchEvent({})").starts_with("TypeError"));
    CHECK(page->boolean("(function () { var e = document.createEvent('Event'); try { target.dispatchEvent(e); return false; } catch (x) { return x.name === 'InvalidStateError'; } })()"));
    CHECK(page->boolean("(function () { var e = document.createEvent('Event'); e.initEvent('init', true, false); var got = false; target.addEventListener('init', function () { got = true; }); target.dispatchEvent(e); return got; })()"));
    // The on<type> handlers: property, content attribute, and `return false`.
    page->eval(R"JS(
        log = [];
        inner.onclick = function (e) { log.push('prop:' + (this === inner) + ':' + e.type); };
        outer.setAttribute('onclick', "log.push('attr:' + (this === outer) + ':' + event.type); return false;");
        var canceled = !inner.dispatchEvent(new MouseEvent('click', { bubbles: true, cancelable: true, clientX: 3 }));
    )JS");
    CHECK_EQ(page->string("log.join(' ')"), "prop:true:click attr:true:click");
    CHECK(page->boolean("canceled === true"));
    CHECK(page->boolean("typeof inner.onclick === 'function' && typeof outer.onclick === 'function' && inner.onmouseover === null"));
    page->eval("outer.removeAttribute('onclick'); inner.onclick = null; log = []; inner.dispatchEvent(new Event('click', { bubbles: true }));");
    CHECK_EQ(page->string("log.join(' ')"), "");
    // From the host: a trusted click with coordinates, cancelable.
    page->eval("log = []; inner.addEventListener('click', function (e) { log.push(e.clientX + ',' + e.clientY + ',' + e.button + ',' + e.isTrusted + ',' + e.pageX + ',' + e.detail + ',' + (e instanceof MouseEvent) + ',' + (e instanceof UIEvent)); e.preventDefault(); });");
    dom::Element* inner = static_cast<dom::Element*>(page->realm->node_of(page->eval("inner").value));
    CHECK(inner != nullptr);
    bindings::Realm::MouseInit click;
    click.client_x = 10;
    click.client_y = 20;
    CHECK(!page->realm->dispatch_mouse_event(*inner, "click", click));
    CHECK_EQ(page->string("log.join(' ')"), "10,20,0,true,10,1,true,true");
    page->eval("log = []; document.addEventListener('keydown', function (e) { log.push(e.key + '/' + e.code + '/' + e.keyCode + '/' + e.ctrlKey + '/' + (e.target === document.body)); });");
    bindings::Realm::KeyInit key;
    key.key = "Enter";
    key.code = "Enter";
    key.key_code = 13;
    dom::Element* body = static_cast<dom::Element*>(page->realm->node_of(page->eval("document.body").value));
    CHECK(page->realm->dispatch_key_event(body, "keydown", key));
    CHECK_EQ(page->string("log.join(' ')"), "Enter/Enter/13/false/true");
    CHECK_EQ(page->realm->stats().uncaught_errors, 0);
    CHECK_EQ(page->console, "");
}

// The engine time a page is accounted is what the wall clock saw: an entry
// nested in another — a listener the script dispatched to — is in the
// outer entry's span and not counted again, and the microtasks that run
// as the outermost entry ends are in it.
void test_the_engine_time_account()
{
    auto page = loaded("<!DOCTYPE html><body></body>");
    page->realm->interpreter().heap().set_stress(false);
    double const before = page->realm->stats().script_ms;
    auto const started = std::chrono::steady_clock::now();
    page->eval(R"JS(
        var n = 0;
        function spin() { for (var i = 0; i < 400000; i++) n += i & 3; }
        document.body.addEventListener('spin', spin);
        document.body.dispatchEvent(new Event('spin'));
        document.body.dispatchEvent(new Event('spin'));
        queueMicrotask(spin);
        spin();
    )JS");
    double const wall = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    double const engine = page->realm->stats().script_ms - before;
    CHECK(engine > 0.0);
    // Never more than the clock saw: the two listener entries once...
    CHECK(engine <= wall + 0.5);
    // ...and nearly all of it, the microtask's spin in: the entry is the
    // whole of the run but for a string copied in and a value out.
    CHECK(engine >= 0.9 * wall);
    CHECK_EQ(page->number("n"), 4.0 * 600000.0);
}

void test_timers_microtasks_and_the_clock()
{
    auto page = loaded("<!DOCTYPE html><body></body>");
    page->eval(R"JS(
        var log = [];
        var f = setTimeout(function (a, b) { log.push('f' + a + b); }, 100, 'A', 'B');
        var g = setTimeout(function () { log.push('g'); }, 50);
        var h = setTimeout(function () { log.push('h'); setTimeout(function () { log.push('nested'); }, 0); }, 100);
        var cleared = setTimeout(function () { log.push('never'); }, 60);
        clearTimeout(cleared);
        setTimeout('log.push("str")', 0);
        queueMicrotask(function () { log.push('micro1'); queueMicrotask(function () { log.push('micro2'); }); });
        log.push('sync');
    )JS");
    // The microtasks ran as the script finished, before any timer.
    CHECK_EQ(page->string("log.join(' ')"), "sync micro1 micro2");
    CHECK(page->boolean("f > 0 && g > f && h > g"));
    CHECK(page->realm->has_pending_timers());
    CHECK_EQ(*page->realm->next_timer_due(), 1000.0);
    page->clock = 1049;
    CHECK(page->realm->run_pending());
    CHECK_EQ(page->string("log.join(' ')"), "sync micro1 micro2 str");
    CHECK(!page->realm->run_pending());
    page->clock = 1100;
    CHECK(page->realm->run_pending());
    // g (50) before f and h (100, in creation order); the nested zero-delay
    // timer set while running waits for the next pump.
    CHECK_EQ(page->string("log.join(' ')"), "sync micro1 micro2 str g fAB h");
    CHECK(page->realm->run_pending());
    CHECK_EQ(page->string("log.join(' ')"), "sync micro1 micro2 str g fAB h nested");
    CHECK(!page->realm->has_pending_timers());
    // Intervals repeat until cleared; a microtask queued in a timer runs
    // right after it, before the next timer.
    page->eval(R"JS(
        log = [];
        var n = 0;
        var iv = setInterval(function () { n++; queueMicrotask(function () { log.push('m' + n); }); log.push('i' + n); if (n === 3) clearInterval(iv); }, 10);
        setTimeout(function () { log.push('t'); }, 25);
    )JS");
    page->clock = 1200;
    CHECK(page->realm->run_pending()); // the interval is due at 1110: one run, re-armed at 1210
    CHECK_EQ(page->string("log.join(' ')"), "i1 m1 t");
    page->clock = 1300;
    page->realm->run_pending();
    page->clock = 1400;
    page->realm->run_pending();
    CHECK_EQ(page->string("log.join(' ')"), "i1 m1 t i2 m2 i3 m3");
    CHECK(!page->realm->has_pending_timers());
    CHECK_EQ(page->realm->stats().timers_fired, 9);
    // requestAnimationFrame gets a timestamp; cancelAnimationFrame takes it back.
    page->eval("log = []; var raf = requestAnimationFrame(function (ts) { log.push('raf:' + (typeof ts === 'number') + ':' + (ts >= 0)); }); cancelAnimationFrame(requestAnimationFrame(function () { log.push('no'); }));");
    page->clock = 1500;
    page->realm->run_pending();
    CHECK_EQ(page->string("log.join(' ')"), "raf:true:true");
    // A throwing timer is reported and the loop goes on.
    page->eval("setTimeout(function () { throw new RangeError('late'); }, 1); setTimeout(function () { log.push('after'); }, 2);");
    page->clock = 1600;
    page->realm->run_pending();
    CHECK(page->console.find("error:Uncaught RangeError: late") != std::string::npos);
    CHECK_EQ(page->string("log.join(' ')"), "raf:true:true after");
    CHECK_EQ(page->realm->stats().uncaught_errors, 1);
    CHECK_EQ(page->number("performance.now()"), 600);
}

void test_document_ready_states_and_load_events()
{
    auto page = loaded(R"HTML(<!DOCTYPE html><html><head><script>
        var log = [document.readyState];
        document.addEventListener('readystatechange', function () { log.push('rs:' + document.readyState); });
        document.addEventListener('DOMContentLoaded', function (e) { log.push('dcl:' + e.bubbles + ':' + (e.target === document)); });
        window.addEventListener('load', function (e) { log.push('load:' + (e.target === document && e.currentTarget === window) + ':' + document.readyState); });
        window.onload = function () { log.push('onload'); };
        document.addEventListener('load', function () { log.push('doc-load-should-not-fire'); });
    </script></head><body onunload="" onload="log.push('body-onload:' + (this === window))"><p>hi</p><script>log.push('inline:' + document.readyState);</script></body></html>)HTML");
    CHECK_EQ(page->string("log.join(' ')"), "loading inline:loading rs:interactive dcl:true:true rs:complete load:true:complete onload");
    CHECK_EQ(page->realm->ready_state(), "complete");
    CHECK_EQ(page->console, "");
}

void test_frame_load_events()
{
    // A page's load waits on its frames: an iframe with nothing to show
    // gets its about:blank document and fires load as the parser inserts it,
    // while the document is still loading; every other iframe the parse left
    // in the tree fires load after DOMContentLoaded, in tree order, without
    // bubbling, and before the window's — which fires once. One inside a
    // template is not in the tree.
    auto page = loaded(R"HTML(<!DOCTYPE html><html><head><script>
        var log = [];
        document.addEventListener('DOMContentLoaded', function () { log.push('dcl'); });
        window.addEventListener('load', function () { log.push('window'); });
        document.addEventListener('load', function () { log.push('bubbled'); });
    </script></head><body>
    <iframe id="first" onload="log.push('first:' + document.readyState + ':' + (event.target === this) + ':' + event.bubbles)"></iframe>
    <div><iframe id="second" srcdoc="<p>x"></iframe></div>
    <template><iframe onload="log.push('template')"></iframe></template>
    <script>document.getElementById('second').addEventListener('load', function () { log.push('second'); });</script>
    </body></html>)HTML");
    CHECK_EQ(page->string("log.join(' ')"), "first:loading:true:false dcl second window");
    CHECK_EQ(page->console, "");
}

void test_named_access_on_the_window()
{
    // An element's id (in any namespace, as browsers have it), and the name
    // of an embed, form, img or object, is a property of the window: one element as itself, several as a
    // collection in tree order — behind the window's own properties, those
    // of Object.prototype and every variable a script declares, and read
    // from the tree as it stands at each lookup.
    auto page = loaded(R"HTML(<!DOCTYPE html><html><body>
    <div id="lone"></div>
    <p id="twice"></p><span id="twice"></span>
    <form name="login"></form><img name="logo"><a name="anchor"></a><svg><g id="drawn"></g></svg>
    <div id="document"></div><div id="toString"></div><div id="declared"></div>
    <script>var declared = 5; var early = typeof later;</script>
    <div id="later"></div>
    </body></html>)HTML");
    CHECK_EQ(page->string("typeof lone + ':' + lone.tagName + ':' + (window.lone === document.getElementById('lone'))"),
        "object:DIV:true");
    CHECK_EQ(page->string("twice.length + ':' + twice[0].tagName + ':' + twice[1].tagName"), "2:P:SPAN");
    CHECK_EQ(page->string("login.tagName + ':' + logo.tagName + ':' + typeof anchor + ':' + typeof drawn"),
        "FORM:IMG:undefined:object");
    CHECK_EQ(page->string("(window.document === document) + ':' + typeof toString + ':' + declared"), "true:function:5");
    CHECK_EQ(page->string("early + ':' + ('lone' in window) + ':' + window.hasOwnProperty('lone')"), "undefined:true:false");
    // A name the tree stops holding stops answering, and one a script sets
    // on the window shadows the element.
    page->eval("document.getElementById('lone').remove(); window.twice = 'mine';");
    CHECK_EQ(page->string("typeof lone + ':' + twice + ':' + typeof later"), "undefined:mine:object");
    // An element drawn in SVG has an inline style of its own, as an HTML
    // one does: pages that draw their icons that way set it constantly.
    page->eval(R"JS(
        var drawing = document.querySelector('svg > g');
        drawing.style.pointerEvents = 'none';
        drawing.style.cssText = 'opacity: 0.5';
    )JS");
    CHECK_EQ(page->string("typeof drawing.style + ':' + drawing.getAttribute('style')"), "object:opacity: 0.5;");
    CHECK_EQ(page->string("drawing.style.opacity + ':' + drawing.style.length"), "0.5:1");
    CHECK_EQ(page->console, "");
}

void test_external_deferred_and_skipped_scripts()
{
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html><head>
<script src="a.js"></script>
<script defer src="../b.js"></script>
<script async src="c.js"></script>
<script type="module">log.push('module');</script>
<script type="text/template"><p>not code</p></script>
<script type="application/ld+json">{"not": "code"}</script>
<script nomodule>log.push('nomodule');</script>
<script src="missing.js" onerror="log.push('error:' + event.type + ':' + (event.target === this))"></script>
<script src="a.js"></script>
</head><body><script>log.push('body'); document.addEventListener('DOMContentLoaded', function () { log.push('dcl'); });</script></body>)HTML");
    page->scripts["https://example.test/dir/a.js"] = "var log = log || []; log.push('a');";
    page->scripts["https://example.test/b.js"] = "log.push('b:' + document.body.tagName);";
    page->scripts["https://example.test/dir/c.js"] = "log.push('c');";
    page->load();
    // a runs at once (twice: two elements), the data blocks are skipped,
    // nomodule runs, the failed fetch fires error, and the deferred and
    // async ones and the module run after the parse in order, before
    // DOMContentLoaded.
    CHECK_EQ(page->string("log.join(' ')"), "a nomodule error:error:true a body b:BODY c module dcl");
    CHECK_EQ(page->realm->stats().scripts_skipped, 2);
    CHECK_EQ(page->realm->stats().external_fetched, 4);
    CHECK_EQ(page->realm->stats().external_failed, 1);
    CHECK_EQ(page->realm->stats().scripts_run, 7);
    CHECK_EQ(page->realm->stats().modules_run, 1);
    CHECK_EQ(page->fetched.size(), 5u);
    CHECK_EQ(page->fetched[1], "https://example.test/b.js");
    CHECK(page->console.find("missing.js could not be loaded") != std::string::npos);
}

void test_module_scripts()
{
    // Module scripts on the page: an inline module and the external one it
    // imports, in one map with live bindings across them; the inline
    // module's base and import.meta.url are the document's, the external
    // one's its own; module code is strict, has no `this` and no
    // document.currentScript; a parser-inserted module waits for the parse
    // in document order with the deferred classic scripts, before
    // DOMContentLoaded, while an async one and a script-inserted one run at
    // once; and a second element naming the same module evaluates nothing
    // twice but still gets its load event.
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html><head>
<script>var log = ['start']; function count_seen() { return window.exported ? window.exported.count : 'none'; }</script>
<script type="module">
  import { count, bump } from './counter.js';
  import * as ns from "./counter.js";
  log.push('module:' + count + ':' + (this === undefined) + ':' + (document.currentScript === null) + ':' + import.meta.url);
  bump(); bump();
  log.push('live:' + count + ':' + ns.count);
  try { undeclared = 1; } catch (e) { log.push('strict:' + e.name); }
  window.exported = ns;
</script>
<script defer src="deferred.js"></script>
<script type="module" src="counter.js" onload="log.push('counter-load')"></script>
<script type="module" async>log.push('async:' + document.readyState);</script>
</head><body><script>log.push('body'); document.addEventListener('DOMContentLoaded', function () { log.push('dcl:' + count_seen()); });
var inserted = document.createElement('script'); inserted.type = 'module'; inserted.textContent = "log.push('inserted:' + document.readyState);"; document.head.appendChild(inserted);</script></body>)HTML");
    page->module("https://example.test/dir/counter.js", "log.push('counter:' + import.meta.url); export let count = 0; export function bump() { count += 1; }");
    page->scripts["https://example.test/dir/deferred.js"] = "log.push('deferred:' + count_seen());";
    page->load();
    CHECK_EQ(page->string("log.join(' ')"),
        "start async:loading body inserted:loading counter:https://example.test/dir/counter.js "
        "module:0:true:true:https://example.test/dir/page.html live:2:2 strict:ReferenceError deferred:2 counter-load dcl:2");
    CHECK_EQ(page->realm->stats().modules_run, 4);
    CHECK_EQ(page->realm->stats().scripts_run, 7);
    CHECK_EQ(page->realm->stats().scripts_failed, 0);
    // The module was fetched once, as a CORS GET with same-origin credentials.
    CHECK_EQ(page->requests.size(), 1u);
    CHECK_EQ(page->requests[0], "GET https://example.test/dir/counter.js");
    CHECK_EQ(page->console, "");

    // Every way a module graph fails: a missing module, a non-JavaScript
    // type, a bare specifier, a syntax error, and a cross-origin module
    // whose response does not allow this origin, each the element's error
    // event and a console line at the time the graph is fetched; a module
    // that throws when it runs is an uncaught error and its element still
    // gets load; a cross-origin module that opens itself with CORS runs.
    auto bad = std::make_unique<Page>(R"HTML(<!DOCTYPE html><body>
<script>var log = [];</script>
<script type="module" src="missing.js" onerror="log.push('missing:' + event.type)"></script>
<script type="module" src="plain.txt" onerror="log.push('plain:' + event.type)"></script>
<script type="module" onerror="log.push('bare:' + event.type)">import x from 'bare';</script>
<script type="module" onerror="log.push('syntax:' + event.type)">export var = 1;</script>
<script type="module" src="thrower.js" onerror="log.push('thrower-error')" onload="log.push('thrower-load')"></script>
<script type="module" src="https://other.test/cors.js" onerror="log.push('cors:' + event.type)" onload="log.push('cors-load')"></script>
<script type="module" src="https://other.test/open.js" onload="log.push('open-load')"></script>
</body>)HTML");
    bad->module("https://example.test/dir/plain.txt", "export default 1", "text/plain");
    bad->module("https://example.test/dir/thrower.js", "throw new RangeError('module boom');");
    bad->module("https://other.test/cors.js", "log.push('cors ran');");
    bad->module("https://other.test/open.js", "log.push('open ran');", "text/javascript", true);
    bad->load();
    CHECK_EQ(bad->string("log.join(' ')"), "missing:error plain:error bare:error syntax:error cors:error thrower-load open ran open-load");
    CHECK_EQ(bad->realm->stats().uncaught_errors, 1);
    CHECK_EQ(bad->realm->stats().scripts_failed, 1);
    CHECK_EQ(bad->realm->stats().external_failed, 3);
    CHECK(bad->console.find("module boom") != std::string::npos);
    CHECK(bad->console.find("not a JavaScript type") != std::string::npos);
    CHECK(bad->console.find("Failed to resolve module specifier 'bare'") != std::string::npos);

    // A top-level await in a page module runs through the checkpoint the
    // host takes on the way out, so the page sees its end before
    // DOMContentLoaded; and import() from a classic script resolves against
    // the document, on the same map; its module, which has to be fetched,
    // runs in a task of its own.
    auto tla = std::make_unique<Page>(R"HTML(<!DOCTYPE html><body><script>var log = [];</script>
<script type="module">log.push('a'); await Promise.resolve(); log.push('b'); window.done = true;</script>
<script>document.addEventListener('DOMContentLoaded', function () { log.push('dcl:' + (window.done === true)); });
import('./m.js').then(function (ns) { log.push('dynamic:' + ns.v + ':' + (ns.v_url === import_url())); });
function import_url() { return 'https://example.test/dir/m.js'; }</script></body>)HTML");
    tla->module("https://example.test/dir/m.js", "export const v = 'v'; export const v_url = import.meta.url;");
    tla->load();
    tla->realm->run_pending();
    CHECK_EQ(tla->string("log.join(' ')"), "a b dcl:true dynamic:v:true");
    CHECK_EQ(tla->console, "");
}

void test_noscript_is_raw_text_with_scripting_on()
{
    auto page = loaded(R"HTML(<!DOCTYPE html><head><noscript><link rel=stylesheet href=x.css></noscript></head><body><noscript><p id=n>Enable scripts</p></noscript><p id=y>shown</p></body>)HTML");
    CHECK(page->boolean("document.getElementById('n') === null"));
    CHECK(page->boolean("document.getElementById('y') !== null"));
    CHECK_EQ(page->string("document.querySelector('body noscript').textContent"), "<p id=n>Enable scripts</p>");
    CHECK_EQ(page->string("document.querySelector('body noscript').innerHTML"), "<p id=n>Enable scripts</p>");
    // innerHTML in a scripting document parses noscript the same way.
    page->eval("document.body.innerHTML = '<noscript><b>raw</b></noscript>';");
    CHECK_EQ(page->number("document.getElementsByTagName('b').length"), 0);
    // With scripting off (no runner) noscript is content.
    auto plain = html::parse_document("<!DOCTYPE html><body><noscript><p id=n>x</p></noscript>");
    CHECK_EQ(html::serialize_children(*plain), "<!DOCTYPE html><html><head></head><body><noscript><p id=\"n\">x</p></noscript></body></html>");
}

void test_document_write_during_parsing()
{
    auto page = loaded(R"HTML(<!DOCTYPE html><body><p id=a>a</p><script>document.write('<p id=w>written</p><scr' + 'ipt>document.write("<b>inner</b>")</scr' + 'ipt>');</script><p id=b>b</p></body>)HTML");
    CHECK_EQ(page->string("Array.prototype.map.call(document.body.children, function (e) { return e.tagName + (e.id ? '#' + e.id : ''); }).join(' ')"),
        "P#a SCRIPT P#w SCRIPT B P#b");
    // After the parse a write opens the document anew (HTML §8.4.3): what
    // it held is gone, and an element written is there when the call returns.
    page->eval("document.write('<p id=late>late</p>'); var seen = document.getElementById('late') !== null; document.close();");
    CHECK(page->boolean("seen"));
    CHECK(page->boolean("document.getElementById('a') === null"));
    CHECK_EQ(page->number("document.getElementsByTagName('p').length"), 1);
    CHECK_EQ(page->console, "");

    // An external script written during the parse is fetched and runs in
    // order, before the markup after it; writeln ends its text with a
    // newline. open() empties the document and answers with it, and what
    // is written until close() — a tag cut between two writes included —
    // is its new contents.
    auto external = std::make_unique<Page>(R"HTML(<!DOCTYPE html><body><script>var log = ['start']; document.write('<scr' + 'ipt src="lib.js"></scr' + 'ipt>'); document.writeln('<p id=w>x</p>'); log.push('after-write');</script><script>log.push('next');</script><p id=z>z</p></body>)HTML");
    external->scripts["https://example.test/dir/lib.js"] = "log.push('lib:' + document.getElementById('w') + ':' + document.getElementById('z'));";
    external->load();
    CHECK_EQ(external->string("log.join(' ')"), "start after-write lib:null:null next");
    CHECK_EQ(external->string("document.body.innerHTML.indexOf('<p id=\"w\">x</p>\\n') >= 0 ? 'newline' : document.body.innerHTML"), "newline");
    CHECK_EQ(external->number("document.getElementsByTagName('p').length"), 2);
    CHECK(external->boolean("document.open() === document"));
    CHECK_EQ(external->number("document.getElementsByTagName('p').length"), 0);
    external->eval("document.write('<p>one</p><p>t'); document.write('wo</p>'); var close_answer = document.close();");
    CHECK(external->boolean("close_answer === undefined"));
    CHECK_EQ(external->string("document.body.innerHTML"), "<p>one</p><p>two</p>");
}

void test_inserted_scripts_run_and_fragment_scripts_do_not()
{
    auto page = loaded("<!DOCTYPE html><body></body>");
    page->eval(R"JS(
        var s = document.createElement('script');
        s.textContent = 'window.ran = (window.ran || 0) + 1;';
        document.body.appendChild(s);
        document.body.appendChild(s); // already started: not again
        var detached = document.createElement('div');
        var s2 = document.createElement('script');
        s2.textContent = 'window.ran += 10;';
        detached.appendChild(s2); // not connected: waits
        document.body.appendChild(detached); // connected now: runs
        document.body.innerHTML += '<script>window.ran += 100;</scr' + 'ipt>'; // a fragment's scripts never run
        var wrapper = document.createElement('div');
        wrapper.innerHTML = '<script>window.ran += 1000;</scr' + 'ipt>';
        document.body.appendChild(wrapper); // still never: already started by the fragment parser
    )JS");
    CHECK_EQ(page->number("window.ran"), 11);
    CHECK_EQ(page->realm->stats().scripts_run, 2); // the appended one and the one connected later; a fragment's never
    CHECK_EQ(page->console, "");
}

// A tab's sessionStorage is its host's: a later document in the same tab —
// a reload, a navigation, a sign-in's redirect back — reads what the first
// wrote; a document at another origin, or in another tab, does not.
void test_session_storage_outlives_the_document()
{
    auto areas = std::make_shared<std::map<std::string, bindings::StorageArea>>();
    bindings::HostHooks hooks;
    hooks.session_storage = [areas](std::string const& origin) { return &(*areas)[origin]; };
    {
        Page first("<!DOCTYPE html>", "https://example.test/a.html", hooks);
        first.load();
        first.eval("sessionStorage.setItem('step', '2');");
    }
    Page again("<!DOCTYPE html>", "https://example.test/b.html", hooks);
    again.load();
    CHECK_EQ(again.string("sessionStorage.getItem('step')"), "2");
    Page other_origin("<!DOCTYPE html>", "https://other.test/", hooks);
    other_origin.load();
    CHECK(other_origin.boolean("sessionStorage.getItem('step') === null"));
    Page other_tab("<!DOCTYPE html>", "https://example.test/a.html");
    other_tab.load();
    CHECK(other_tab.boolean("sessionStorage.getItem('step') === null"));
}

void test_window_location_url_storage_navigator()
{
    auto page = loaded("<!DOCTYPE html><body></body>");
    CHECK_EQ(page->string("location.href"), "https://example.test/dir/page.html");
    CHECK_EQ(page->string("location.protocol + '|' + location.host + '|' + location.hostname + '|' + location.port + '|' + location.pathname + '|' + location.search + '|' + location.hash + '|' + location.origin"),
        "https:|example.test|example.test||/dir/page.html|||https://example.test");
    CHECK(page->boolean("window.location === document.location && location === window.location && String(location) === location.href"));
    CHECK(page->boolean("window === self && window === top && window === globalThis && window.window === window && document.defaultView === window"));
    page->eval("location.href = 'other.html?q=1#frag';");
    CHECK_EQ(page->navigations.size(), 1u);
    CHECK_EQ(page->navigations[0].serialize(), "https://example.test/dir/other.html?q=1#frag");
    // A fragment of the page's own document is the page's to move to, at
    // once: the host is told, and loads nothing.
    page->eval("location.hash = 'top'; window.hashSeen = location.hash; location.assign('/root');");
    CHECK_EQ(page->string("hashSeen"), "#top");
    CHECK_EQ(page->fragment_navigations.size(), 1u);
    CHECK_EQ(page->fragment_navigations[0].serialize(), "https://example.test/dir/page.html#top");
    CHECK_EQ(page->navigations.size(), 2u);
    CHECK_EQ(page->navigations[1].serialize(), "https://example.test/root");
    page->eval("history.pushState({ p: 1 }, '', '/pushed?x=2');");
    CHECK_EQ(page->string("location.pathname + location.search"), "/pushed?x=2");
    CHECK(page->boolean("history.state.p === 1 && history.length === 3"));
    CHECK(page->throws("history.pushState(null, '', 'https://other.test/')").starts_with("SecurityError"));
    // URL and URLSearchParams.
    page->eval("var u = new URL('../a/b?x=1&y=two%20words&x=3#h', 'https://h.test/p/q/');");
    CHECK_EQ(page->string("u.href"), "https://h.test/p/a/b?x=1&y=two%20words&x=3#h");
    CHECK_EQ(page->string("u.pathname + u.search + u.hash + u.origin + u.host"), "/p/a/b?x=1&y=two%20words&x=3#hhttps://h.testh.test");
    CHECK_EQ(page->string("u.searchParams.get('y') + '|' + u.searchParams.getAll('x').join(',') + '|' + u.searchParams.has('z')"), "two words|1,3|false");
    page->eval("u.searchParams.set('x', '9'); u.searchParams.append('z', 'a b'); u.searchParams.delete('y'); u.hash = 'new';");
    CHECK_EQ(page->string("u.href"), "https://h.test/p/a/b?x=9&z=a+b#new");
    CHECK_EQ(page->string("new URLSearchParams({ a: 1, b: 'x y' }).toString() + ' ' + new URLSearchParams('?k=v&k=w').getAll('k').length + ' ' + new URLSearchParams([['p', 'q']]).get('p')"), "a=1&b=x+y 2 q");
    // forEach hands the callback the value and the name: two strings made
    // one after the other, the first of which must outlive the second's
    // making (the page collects at every allocation).
    CHECK_EQ(page->string("(function () { var seen = []; new URLSearchParams('alpha=first&beta=second').forEach(function (value, name) { seen.push(name + '=' + value); }); return seen.join('&'); })()"), "alpha=first&beta=second");
    CHECK(page->throws("new URL('nope')").starts_with("TypeError"));
    CHECK(page->boolean("URL.canParse('https://x.test') && !URL.canParse('nope') && u instanceof URL && JSON.stringify({ u: u }) === '{\"u\":\"https://h.test/p/a/b?x=9&z=a+b#new\"}'"));
    // Storage.
    page->eval("localStorage.setItem('k', 'v'); localStorage.other = 5; sessionStorage.setItem('s', '1');");
    CHECK_EQ(page->string("localStorage.getItem('k') + localStorage.k + localStorage.other + localStorage.length + localStorage.key(1) + (localStorage.getItem('nope') === null) + sessionStorage.length"), "vv52othertrue1");
    page->eval("localStorage.removeItem('k'); delete localStorage.other;");
    CHECK_EQ(page->number("localStorage.length"), 0);
    // An area holds 5 MB of text, names and values together: what would pass it
    // is refused and changes nothing, by either way of writing.
    page->eval("var full = 'x'.repeat(5 * 1024 * 1024 - 1); localStorage.k = full; var refused = [];"
               "for (const put of [() => localStorage.setItem('m', ''), () => { localStorage.m = 'v'; }, () => localStorage.setItem('k', full + 'y')])"
               "  try { put(); } catch (e) { refused.push(e.name); }");
    CHECK_EQ(page->string("refused.join() + (localStorage.k === full) + localStorage.length"), "QuotaExceededError,QuotaExceededError,QuotaExceededErrortrue1");
    page->eval("localStorage.k = 'short'; localStorage.m = '\\u00e9'.repeat(4 * 1024 * 1024);"); // by characters, not by the bytes they are kept in
    CHECK_EQ(page->number("localStorage.m.length"), 4 * 1024 * 1024);
    page->eval("localStorage.clear();");
    CHECK(page->boolean("localStorage instanceof Storage && Object.keys(sessionStorage).join() === 's'"));
    // Navigator, screen, sizes, media.
    // HTML's Gecko compatibility mode, as the user agent string claims.
    CHECK_EQ(page->string("[navigator.appCodeName, navigator.appName, navigator.product, navigator.productSub, navigator.vendor, navigator.appVersion.slice(0, 5)].join()"),
        "Mozilla,Netscape,Gecko,20100101,,5.0 (");
    CHECK(page->boolean("navigator.userAgent === 'Mozilla/5.0 TestAgent Sashfold/0.0' && navigator.language === 'en-US' && navigator.languages.length === 2 && navigator.onLine && navigator.cookieEnabled && !('serviceWorker' in navigator)"));
    // A PDF viewer, so pdfViewerEnabled and HTML §8.9.1.6's fixed lists:
    // five plugins, two MIME types, the same objects on every read and
    // through every path; no deviceMemory, which Gecko does not have; GPC.
    CHECK(page->boolean("navigator.pdfViewerEnabled && !('deviceMemory' in navigator) && navigator.globalPrivacyControl === true"));
    CHECK_EQ(page->string("Array.from(navigator.plugins, p => p.name).join('|')"),
        "PDF Viewer|Chrome PDF Viewer|Chromium PDF Viewer|Microsoft Edge PDF Viewer|WebKit built-in PDF");
    CHECK_EQ(page->string("(function () { var p = navigator.plugins, m = navigator.mimeTypes; return [p.length, m.length, p[1].length, p[1].description, p[1].filename,"
                          " m[0].type, m[1].type, m[1].suffixes, m[1].description, m[0].enabledPlugin.name].join('|'); })()"),
        "5|2|2|Portable Document Format|internal-pdf-viewer|application/pdf|text/pdf|pdf|Portable Document Format|PDF Viewer");
    CHECK(page->boolean("navigator.plugins === navigator.plugins && navigator.plugins[0] === navigator.plugins.item(0)"
                        " && navigator.plugins['Chrome PDF Viewer'] === navigator.plugins.namedItem('Chrome PDF Viewer')"
                        " && navigator.plugins[2][0] === navigator.mimeTypes['application/pdf'] && navigator.mimeTypes.namedItem('text/pdf') === navigator.mimeTypes[1]"
                        " && navigator.plugins instanceof PluginArray && navigator.plugins[0] instanceof Plugin && navigator.mimeTypes[0] instanceof MimeType"
                        " && navigator.mimeTypes instanceof MimeTypeArray && navigator.plugins.item(5) === null && navigator.plugins.namedItem('x') === null"
                        " && Object.keys(navigator.plugins).join() === '0,1,2,3,4' && navigator.plugins.refresh() === undefined"));
    CHECK(page->boolean("innerWidth === 1024 && innerHeight === 768 && screen.width === 1024 && devicePixelRatio === 1"));
    CHECK(page->boolean("matchMedia('(min-width: 500px)').matches && !matchMedia('(max-width: 500px)').matches && matchMedia('screen').media === 'screen'"));
    // A MediaQueryList answers for the viewport as it is, and when the host
    // says the window changed size the window hears resize and each list
    // whose answer moved hears change, by either way of listening.
    page->eval(R"JS(
        var heard = [];
        var narrow = matchMedia('(max-width: 600px)'), wide = matchMedia('(min-width: 900px)');
        narrow.addEventListener('change', function (e) { heard.push('narrow ' + e.matches + ' ' + (e instanceof MediaQueryListEvent) + ' ' + e.media); });
        wide.addListener(function (e) { heard.push('wide ' + e.matches); });
        wide.onchange = function () { heard.push('handler'); };
        addEventListener('resize', function () { heard.push('resize ' + innerWidth); });
    )JS");
    page->realm->viewport_changed(500, 400);
    CHECK_EQ(page->string("heard.join(', ')"), "");
    while (page->realm->run_pending()) {
    }
    CHECK_EQ(page->string("heard.join(', ')"), "resize 500, narrow true true (max-width: 600px), wide false, handler");
    CHECK(page->boolean("narrow.matches && !wide.matches && innerHeight === 400"));
    page->realm->viewport_changed(1024, 768);
    while (page->realm->run_pending()) {
    }
    CHECK(page->boolean("typeof fetch === 'function' && typeof XMLHttpRequest === 'function' && typeof Promise === 'function'"));
    // Promise reactions and queueMicrotask share the checkpoint's queue.
    page->eval("var order = []; Promise.resolve().then(function () { order.push('reaction'); }); queueMicrotask(function () { order.push('microtask'); }); order.push('sync');");
    CHECK_EQ(page->string("order.join(' ')"), "sync reaction microtask");
    // An unhandled rejection is reported to the console in the task that
    // follows the checkpoint it was left unhandled by.
    page->eval("Promise.reject(new TypeError('nobody listens'));");
    CHECK(page->console.find("Uncaught (in promise)") == std::string::npos);
    for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    CHECK(page->console.find("error:Uncaught (in promise) TypeError: nobody listens") != std::string::npos);
    CHECK_EQ(page->string("btoa('hello') + '|' + atob('aGVsbG8=') + '|' + atob(' aGk ')"), "aGVsbG8=|hello|hi");
    CHECK(page->throws("btoa('\\u0100')").starts_with("InvalidCharacterError"));
    CHECK(page->boolean("(function () { var o = structuredClone({ a: [1, { b: 2 }] }); return o.a[1].b === 2; })()"));
    CHECK(page->boolean("(function () { var e = new DOMException('m', 'NotFoundError'); return e.name === 'NotFoundError' && e.message === 'm' && e.code === 8 && e instanceof Error && DOMException.NOT_FOUND_ERR === 8; })()"));
    CHECK(page->boolean("typeof requestAnimationFrame === 'function' && typeof getComputedStyle === 'function' && typeof alert === 'function' && confirm('q') === false && prompt('p') === null"));
    CHECK(page->console.find("info:alert") == std::string::npos);
    // Cookies through the realm's own jar.
    page->eval("document.cookie = 'a=1; path=/'; document.cookie = 'b=2'; document.cookie = 'a=3';");
    CHECK_EQ(page->string("document.cookie"), "a=3; b=2");
    page->eval("document.cookie = 'b=; max-age=0';");
    CHECK_EQ(page->string("document.cookie"), "a=3");
    // An intersection observer measures at the end of a turn and delivers in
    // the task after it; a page with no layout has no boxes, so nothing it
    // watches is intersecting (test_intersection_observer has the geometry).
    page->eval("var io = new IntersectionObserver(function (entries, observer) { window.seen = entries.length + ':' + entries[0].isIntersecting + ':' + (entries[0].target === document.body) + ':' + (observer === io); }); io.observe(document.body); io.observe(document.documentElement);");
    page->clock += 10;
    page->realm->run_pending();
    page->realm->run_pending();
    CHECK_EQ(page->string("window.seen"), "2:false:true:true");
    CHECK(page->boolean("(function () { var m = new MutationObserver(function () {}); m.observe(document.body, { childList: true }); return m.takeRecords().length === 0; })()"));
    CHECK_EQ(page->realm->stats().uncaught_errors, 0);
}

void test_uncaught_errors_are_reported_and_counted()
{
    auto page = loaded(R"HTML(<!DOCTYPE html><body>
<script>throw new TypeError('boom');</script>
<script>var log = ['after']; window.onerror = function (message, source, line, column, error) { log.push('onerror:' + message + ':' + (error instanceof SyntaxError)); return true; };</script>
<script>nope(</script>
<script>window.onerror = null; document.body.addEventListener('x', function () { throw new Error('in listener'); }); document.body.addEventListener('x', function () { log.push('second listener still runs'); }); document.body.dispatchEvent(new Event('x'));</script>
</body>)HTML");
    CHECK(page->console.find("error:Uncaught TypeError: boom") != std::string::npos);
    CHECK_EQ(page->string("log[0]"), "after");
    CHECK(page->string("log[1]").starts_with("onerror:Uncaught SyntaxError"));
    CHECK(page->string("log[1]").ends_with(":true"));
    CHECK_EQ(page->string("log[2]"), "second listener still runs");
    CHECK_EQ(page->realm->stats().scripts_run, 4);
    CHECK_EQ(page->realm->stats().scripts_failed, 2);
    CHECK_EQ(page->realm->stats().uncaught_errors, 3);
    // The one window.onerror swallowed is not on the console; the listener's is.
    CHECK(page->console.find("Uncaught SyntaxError") == std::string::npos);
    CHECK(page->console.find("Uncaught Error: in listener") != std::string::npos);
}

// The layout a computed value needs may restyle the element first, which
// replaces what the style held (the animated transforms, say): the value
// read is the one after that layout, never the freed one before it.
void test_computed_style_restyled_by_its_layout()
{
    bindings::HostHooks hooks;
    css::ComputedStyle style;
    style.display = css::Display::Block;
    style.transforms = std::make_shared<css::Transforms const>();
    hooks.computed_style = [&style](dom::Element const&) -> css::ComputedStyle const* { return &style; };
    hooks.layout_box = [&style](dom::Element const& element) -> std::optional<bindings::LayoutBox> {
        if (element.is_html("p")) {
            css::Transforms moved;
            moved.origin_x = { 0, 25 };
            moved.origin_y = { 0, 10 };
            style.transforms = std::make_shared<css::Transforms const>(std::move(moved));
        } else if (element.is_html("div")) {
            style.transforms.reset();
        } else {
            return std::nullopt;
        }
        return bindings::LayoutBox { 8, 40, 300, 20 };
    };
    Page page("<!DOCTYPE html><body><p id=o>origin</p><div id=t>transform</div></body>", "https://example.test/", std::move(hooks));
    page.load();
    CHECK_EQ(page.string("getComputedStyle(document.getElementById('o')).getPropertyValue('transform-origin')"), "75px 2px");
    css::Transforms listed;
    listed.list = std::make_shared<css::TransformList const>();
    style.transforms = std::make_shared<css::Transforms const>(std::move(listed));
    CHECK_EQ(page.string("getComputedStyle(document.getElementById('t')).getPropertyValue('transform')"), "none");
    CHECK_EQ(page.console, "");
}

void test_layout_and_style_hooks()
{
    bindings::HostHooks hooks;
    hooks.layout_box = [](dom::Element const& element) -> std::optional<bindings::LayoutBox> {
        if (element.is_html("p"))
            return bindings::LayoutBox { 8, 40, 300, 20 };
        // A box broken across two columns: the union, and its two pieces.
        if (element.is_html("div")) {
            bindings::LayoutBox box { 8, 40, 210, 50 };
            box.pieces = { { 8, 40, 100, 50 }, { 118, 40, 100, 30 } };
            return box;
        }
        return std::nullopt;
    };
    css::ComputedStyle style;
    style.display = css::Display::Block;
    style.color = Color::rgb(255, 0, 0);
    style.font_size = 24;
    style.position = css::Position::Relative;
    style.opacity = 0.5f;
    hooks.computed_style = [&style](dom::Element const&) -> css::ComputedStyle const* { return &style; };
    hooks.scroll_position = [](dom::Document const&) { return std::pair<int, int> { 0, 30 }; };
    Page page("<!DOCTYPE html><body><p id=p>text</p><span id=s>hidden</span><div id=d></div></body>", "https://example.test/", std::move(hooks));
    page.load();
    CHECK_EQ(page.string("(function () { var d = document.getElementById('d'); var r = d.getClientRects(); return [r.length, r[1].left, r[1].top, r[1].height, d.getBoundingClientRect().width].join(); })()"), "2,118,10,30,210");
    CHECK_EQ(page.string("(function () { var r = document.getElementById('p').getBoundingClientRect(); return [r.x, r.y, r.width, r.height, r.top, r.right, r.bottom, r.left].join(); })()"), "8,10,300,20,10,308,30,8");
    CHECK_EQ(page.string("(function () { var p = document.getElementById('p'); return [p.offsetWidth, p.offsetHeight, p.offsetTop, p.offsetLeft, p.clientWidth, p.getClientRects().length].join(); })()"), "300,20,40,8,300,1");
    CHECK_EQ(page.string("(function () { var s = document.getElementById('s'); var r = s.getBoundingClientRect(); return [s.offsetWidth, r.width, s.getClientRects().length, s.checkVisibility()].join(); })()"), "0,0,0,false");
    CHECK_EQ(page.string("(function () { var c = getComputedStyle(document.getElementById('p')); return [c.display, c.color, c.fontSize, c.position, c.opacity, c.getPropertyValue('font-size'), c.width, c.height].join('|'); })()"),
        "block|rgb(255, 0, 0)|24px|relative|0.5|24px|300px|20px");
    // A maximum that is no maximum reads as none (css-sizing-3 §5.2).
    CHECK_EQ(page.string("(function () { var c = getComputedStyle(document.getElementById('p')); return [c.maxWidth, c.maxHeight, c.minWidth].join('|'); })()"),
        "none|none|auto");
    // Properties that read empty before, and the logical ones as the
    // physical ones they map to.
    CHECK_EQ(page.string("(function () { var c = getComputedStyle(document.getElementById('p')); return [c.verticalAlign, c.writingMode, c.textIndent, c.listStyleType, "
                         "c.quotes, c.counterReset, c.strokeWidth, c.fillRule, c.tableLayout, c.inlineSize, c.marginInlineStart === c.marginLeft, c.length > 230].join('|'); })()"),
        "baseline|horizontal-tb|0px|disc|auto|none|1px|nonzero|auto|300px|true|true");
    CHECK(page.throws("getComputedStyle(document.body).display = 'none'").starts_with("NoModificationAllowedError"));
    CHECK(page.boolean("scrollY === 30 && pageYOffset === 30 && scrollX === 0"));
    CHECK(page.boolean("(function () { var r = document.getElementById('p').getBoundingClientRect(); return JSON.stringify(r.toJSON()).indexOf('\"width\":300') > 0; })()"));
    CHECK_EQ(page.console, "");

    // A display of two device px per CSS px: the host answers in CSS px
    // already, the page sees the ratio, and matchMedia judges in CSS px.
    bindings::HostHooks scaled_hooks;
    scaled_hooks.device_scale = 2;
    scaled_hooks.viewport_width = 512;
    scaled_hooks.viewport_height = 384;
    scaled_hooks.layout_box = [](dom::Element const& element) -> std::optional<bindings::LayoutBox> {
        if (element.is_html("p"))
            return bindings::LayoutBox { 4, 20, 150, 10 };
        return std::nullopt;
    };
    Page scaled("<!DOCTYPE html><body><p id=p>text</p></body>", "https://example.test/", std::move(scaled_hooks));
    scaled.load();
    CHECK(scaled.boolean("devicePixelRatio === 2 && innerWidth === 512 && innerHeight === 384 && screen.width === 512"));
    CHECK(scaled.boolean("matchMedia('(max-width: 512px)').matches && !matchMedia('(min-width: 513px)').matches && matchMedia('(min-resolution: 2dppx)').matches"));
    CHECK_EQ(scaled.string("(function () { var r = document.getElementById('p').getBoundingClientRect(); return [r.x, r.y, r.width, r.height].join(); })()"), "4,20,150,10");
    CHECK_EQ(scaled.console, "");
}

// A page answered by a real style resolver and layout, as the renderer and
// the test runners answer it: the oracle is made once the page has its
// document, and the hooks reach it through the slot.
struct LaidOutPage {
    std::shared_ptr<std::unique_ptr<bindings::LayoutOracle>> slot = std::make_shared<std::unique_ptr<bindings::LayoutOracle>>();
    std::unique_ptr<Page> page;

    explicit LaidOutPage(std::string_view html)
    {
        bindings::HostHooks hooks;
        auto const oracle = slot;
        hooks.layout_box = [oracle](dom::Element const& element) { return (*oracle)->box(element); };
        hooks.computed_style = [oracle](dom::Element const& element) { return (*oracle)->style(element); };
        hooks.computed_pseudo_style = [oracle](dom::Element const& element, std::string_view pseudo) { return (*oracle)->pseudo_style(element, pseudo); };
        hooks.layout_pseudo_box = [oracle](dom::Element const& element, std::string_view pseudo) { return (*oracle)->pseudo_box(element, pseudo); };
        hooks.element_scroll = [oracle](dom::Element const& element) { return (*oracle)->element_scroll(element); };
        hooks.scroll_element = [oracle](dom::Element const& element, float x, float y) { (*oracle)->scroll_element(element, x, y); };
        std::string const url = "https://example.test/";
        page = std::make_unique<Page>(html, url, std::move(hooks));
        *slot = std::make_unique<bindings::LayoutOracle>(*page->document, *net::parse_url(url), css::SheetFetcher {},
            css::MediaContext { 800, 600, 1 });
        (*slot)->set_realm(page->realm.get());
        page->load();
    }
};

// What a script reads back of boxes placed by an anchor: the lengths its
// functions came to, the fallback layout chose, a ::backdrop's own fallback,
// and a box that opened inside another box of the top layer, whose backdrop
// is not the box itself.
void test_boxes_placed_by_an_anchor()
{
    LaidOutPage laid(R"HTML(<!DOCTYPE html><style>
body { margin: 0 }
#anchor { anchor-name: --a; position: absolute; left: 100px; top: 50px; width: 40px; height: 30px }
#below { position: absolute; left: anchor(--a left); top: anchor(--a bottom); width: anchor-size(--a width); height: 10px }
@position-try --other { left: 300px }
#moved { position: absolute; left: 9999px; top: 0; width: 20px; height: 20px; position-try-fallbacks: --other }
#dialog::backdrop { left: 9999px; width: 100px; height: 100px; position-try-fallbacks: --other }
#inner { position: fixed; inset: auto; left: 20px; top: 30px; margin: 0; padding: 0; border: 0; width: 60px; height: 40px }
#outer { margin: 0; padding: 0; border: 0; inset: 0 auto auto 0; width: 200px; height: 200px }
#nth { width: calc(sibling-index() * 10px) }
</style><body><div id=anchor></div><div id=below></div><div id=moved></div><dialog id=dialog>x</dialog>
<div popover id=outer>o<div popover id=inner>i</div></div><div><i></i><div id=nth></div></div></body>)HTML");
    Page& page = *laid.page;
    CHECK_EQ(page.string("(function () { var c = getComputedStyle(below); return [c.left, c.top, c.width].join(); })()"), "100px,80px,40px");
    CHECK_EQ(page.string("getComputedStyle(moved).left + ',' + moved.offsetLeft"), "300px,300");
    page.eval("dialog.showModal();");
    CHECK_EQ(page.string("getComputedStyle(dialog, '::backdrop').left"), "300px");
    page.eval("dialog.close(); outer.showPopover(); inner.showPopover();");
    CHECK_EQ(page.string("(function () { var r = inner.getBoundingClientRect(); return [r.x, r.y, r.width, r.height].join(); })()"), "20,30,60,40");
    CHECK_EQ(page.string("getComputedStyle(nth).width"), "20px");
}

// Where boxes with nothing in them are, and what details with no summary of
// their own show: the browser's, which opens and closes them.
void test_empty_boxes_and_shown_summaries()
{
    LaidOutPage laid(R"HTML(<!DOCTYPE html><body style="margin:0; font-size:20px">
<div>text<a id=named></a> more</div><div style="height:10px"></div><div><span id=alone></span></div>
<details id=bare>told</details><details id=own><summary>Own</summary>told</details></body>)HTML");
    Page& page = *laid.page;
    page.eval("function at(e) { const r = e.getClientRects(); return r.length + ':' + (r.length ? r[0].width + ',' + (r[0].top > 0) + ',' + (r[0].left > 0) : ''); }");
    CHECK_EQ(page.string("at(named)"), "1:0,true,true");
    CHECK_EQ(page.string("at(alone)"), "1:0,true,false");
    CHECK_EQ(page.string("String(alone.offsetTop > named.offsetTop + 10)"), "true");
    // A summary of its own takes the place of the browser's, and back.
    CHECK_EQ(page.string("getComputedStyle(bare, '::before').content"), "\"Details\"");
    CHECK_EQ(page.string("getComputedStyle(own, '::before').content"), "none");
    CHECK_EQ(page.string("String(bare.offsetHeight > 0 && bare.offsetHeight == own.offsetHeight)"), "true");
    page.eval("var late = document.createElement('summary'); bare.append(late);");
    CHECK_EQ(page.string("getComputedStyle(bare, '::before').content + (bare.offsetHeight == own.offsetHeight)"), "nonetrue");
    page.eval("late.remove();");
    CHECK_EQ(page.string("getComputedStyle(bare, '::before').content"), "\"Details\"");
    // A click on its line opens it; one on what it told does not close it.
    dom::Element& details = static_cast<dom::Element&>(*page.realm->node_of(page.eval("bare").value));
    auto const click = [&](std::string const& where) {
        bindings::MouseInit init;
        init.client_x = 5;
        init.client_y = static_cast<int>(page.number(where));
        page.realm->pointer_pressed(details, init);
        page.realm->pointer_released(&details, init, true);
    };
    click("bare.getBoundingClientRect().top + 5");
    CHECK_EQ(page.string("String(bare.open)"), "true");
    click("bare.getBoundingClientRect().bottom - 5");
    CHECK_EQ(page.string("String(bare.open)"), "true");
    click("bare.getBoundingClientRect().top + 5");
    CHECK_EQ(page.string("String(bare.open)"), "false");
    page.eval("bare.click();");
    CHECK_EQ(page.string("String(bare.open)"), "false");
    CHECK_EQ(page.console, "");
}

// What is parsed after the last script that measured is measured too.
void test_measures_what_was_parsed_last()
{
    LaidOutPage laid(R"HTML(<!DOCTYPE html><body><div id=first style="height:20px"></div>
<script>var log = [first.offsetHeight]; document.addEventListener('DOMContentLoaded', function () { log.push(last.offsetHeight); });</script>
<div id=last style="height:30px"></div></body>)HTML");
    laid.page->eval("log.push(last.offsetHeight);");
    CHECK_EQ(laid.page->string("log.join()"), "20,30,30");
}

// The pointer given to an element: its events go there whatever is under the
// pointer, the click too, until the button comes up or it is let go.
void test_pointer_capture()
{
    Page page("<!DOCTYPE html><div id=knob></div><div id=other></div>");
    page.load();
    page.eval(R"JS(var log = [];
for (const type of ['pointerdown', 'gotpointercapture', 'pointermove', 'mousemove', 'pointerup', 'lostpointercapture', 'mouseup', 'click'])
    document.addEventListener(type, event => log.push(type + ' ' + (event.target.id || event.target.nodeName)));
function error(run) { try { run(); return 'none'; } catch (e) { return e.name; } })JS");
    dom::Element& knob = static_cast<dom::Element&>(*page.realm->node_of(page.eval("knob").value));
    dom::Element& other = static_cast<dom::Element&>(*page.realm->node_of(page.eval("other").value));
    bindings::MouseInit const init;
    // With no button held there is nothing to capture; an id that is no
    // pointer's and an element outside the document are errors.
    page.eval("knob.setPointerCapture(1);");
    CHECK_EQ(page.string("String(knob.hasPointerCapture(1))"), "false");
    CHECK_EQ(page.string("error(() => knob.setPointerCapture(7)) + error(() => document.createElement('p').setPointerCapture(1))"), "NotFoundErrorInvalidStateError");
    page.eval("knob.addEventListener('pointerdown', event => { knob.setPointerCapture(event.pointerId); log.push(knob.hasPointerCapture(1)); }, { once: true });");
    page.realm->pointer_moved(&knob, init, false);
    page.realm->pointer_pressed(knob, init);
    page.realm->pointer_moved(&other, init, true);
    page.realm->pointer_released(&other, init, true);
    CHECK_EQ(page.string("log.join()"),
        "true,pointerdown knob,gotpointercapture knob,pointermove knob,mousemove knob,pointerup knob,lostpointercapture knob,mouseup knob,click knob");
    // Let go in the middle of the drag, it is under the pointer again.
    page.eval("log = []; knob.setPointerCapture(1); knob.addEventListener('pointerdown', () => knob.setPointerCapture(1), { once: true });");
    page.realm->pointer_pressed(knob, init);
    page.realm->pointer_moved(&other, init, true);
    page.eval("knob.releasePointerCapture(1);");
    page.realm->pointer_moved(&other, init, true);
    page.eval("other.addEventListener('pointermove', () => other.setPointerCapture(1), { once: true });");
    page.realm->pointer_moved(&other, init, true);
    page.eval("other.remove();");
    page.realm->pointer_released(&knob, init, true);
    CHECK_EQ(page.string("log.filter(said => !said.startsWith('mouse')).join()"),
        "pointerdown knob,gotpointercapture knob,pointermove knob,lostpointercapture knob,pointermove other,pointermove other,pointerup knob,click knob");
    CHECK_EQ(page.console, "");
}

// A listener added with a signal goes when the signal aborts.
void test_listeners_with_a_signal()
{
    Page page("<!DOCTYPE html><p id=p></p>");
    page.load();
    page.eval(R"JS(var log = [], stop = new AbortController();
p.addEventListener('x', () => log.push('a'), { signal: stop.signal });
p.addEventListener('x', () => { log.push('b'); stop.abort(); });
p.addEventListener('x', () => log.push('c'), { signal: stop.signal });
p.dispatchEvent(new Event('x')); p.dispatchEvent(new Event('x'));
p.addEventListener('x', () => log.push('d'), { signal: stop.signal });
try { p.addEventListener('x', null, { signal: null }); } catch (e) { log.push(e.name); }
p.dispatchEvent(new Event('x'));)JS");
    CHECK_EQ(page.string("log.join()"), "a,b,b,TypeError,b");
}

// A box that scrolls, as a script reads and moves it: its offsets held
// within its reach, its scroll size its content's, a scroll event once per
// turn however often it moved, and scrollIntoView bringing a child up.
void test_element_scrolling()
{
    LaidOutPage laid(R"HTML(<!DOCTYPE html><body style="margin:0">
<div id=s style="overflow:auto; width:100px; height:50px"><div style="width:300px; height:40px"></div><p id=deep style="margin:0; height:20px">deep</p><div style="height:200px"></div></div>
<div id=plain style="width:100px; height:10px"></div></body>)HTML");
    Page& page = *laid.page;
    CHECK_EQ(page.string("[s.scrollTop, s.scrollLeft, s.scrollWidth, s.scrollHeight, s.clientHeight].join()"), "0,0,300,260,50");
    page.eval("var heard = 0; s.addEventListener('scroll', function () { heard++; }); s.scrollTop = 30; s.scrollTop = 35;");
    CHECK_EQ(page.string("[s.scrollTop, heard].join()"), "35,0");
    while (page.realm->run_pending()) {
    }
    CHECK_EQ(page.number("heard"), 1);
    page.eval("s.scrollTo({ left: 1000 }); s.scrollBy(0, -5);");
    CHECK_EQ(page.string("[s.scrollLeft, s.scrollTop].join()"), "200,30");
    page.eval("s.scrollTop = 0; deep.scrollIntoView();");
    CHECK_EQ(page.number("s.scrollTop"), 40);
    page.eval("plain.scrollTop = 20;");
    CHECK_EQ(page.string("[plain.scrollTop, plain.scrollHeight].join()"), "0,10");
    CHECK_EQ(page.console, "");
}

// Scrolling where one axis is clipped or the content starts at the right,
// what `overflow` reads back as, and a point outside a clipped corner.
void test_overflow_of_a_box()
{
    LaidOutPage laid(R"HTML(<!DOCTYPE html><style>.s { width: 100px; height: 100px } .s > div { width: 300px; height: 250px }</style><body style="margin:0">
<div id=one class=s style="overflow: clip scroll"><div></div></div>
<div id=back class=s style="overflow: scroll; direction: rtl"><div></div></div>
<div id=mixed style="overflow: visible auto"></div>
<div id=cut style="overflow: clip; width: 100px; height: 100px"><div style="width: 200px; height: 10px"></div></div>
<input id=field value="a long value that does not fit its field at all" style="width: 60px">
</body>)HTML");
    Page& page = *laid.page;
    page.eval("one.scrollTo(40, 50); back.scrollTo(-40, 10);");
    CHECK_EQ(page.string("[one.scrollLeft, one.scrollTop, one.scrollWidth, one.scrollHeight].join()"), "0,50,300,250");
    CHECK_EQ(page.string("[back.scrollLeft, back.scrollTop, back.scrollWidth].join()"), "-40,10,300");
    page.eval("back.scrollLeft = 25;");
    CHECK_EQ(page.string("String(Object.is(back.scrollLeft, 0))"), "true");
    CHECK_EQ(page.string("[one, back, mixed, cut].map(e => getComputedStyle(e).overflow).join()"), "clip scroll,scroll,auto,clip");
    CHECK_EQ(page.number("cut.scrollWidth"), 200);
    CHECK(page.boolean("field.scrollWidth > field.clientWidth"));
    page.eval("field.scrollLeft = 12;");
    CHECK_EQ(page.number("field.scrollLeft"), 12);
    CHECK_EQ(page.string("(function () { var d = document.createElement('div'); d.style.overflow = 'clip clip'; d.style.scrollbarGutter = 'both-edges stable';"
                         " return d.style.overflow + '|' + d.style.scrollbarGutter; })()"),
        "clip|stable both-edges");
    // A shorthand reads back from its parts once one of them is written again.
    CHECK_EQ(page.string("(function () { var d = document.createElement('div'); d.style.overflow = 'auto'; d.style.overflowY = 'hidden'; d.style.margin = '1px';"
                         " d.style.marginTop = '2px'; return d.style.overflow + '|' + d.style.margin; })()"),
        "auto hidden|2px 1px 1px");
    CHECK(page.boolean("CSS.supports('scrollbar-gutter', 'stable') && !CSS.supports('scrollbar-gutter', 'both-edges')"));
    CHECK_EQ(page.console, "");
}

// What a script reads after a change comes from boxes kept where nothing
// changed and laid out again where something did: a page laid out so must
// be the page laid out whole (layout::check_layouts). Each page here is
// one that once was not. The flex row at the top of each is a box taken
// again in every layout, so that every layout is compared.
void test_kept_boxes_are_what_a_layout_makes()
{
    layout::check_layouts(true);
    struct Off {
        ~Off() { layout::check_layouts(false); }
    } const off;
    // How many layouts a page had compared, and that none of them differed.
    auto const compared_alike = [](layout::LayoutCheckCounts const& before, char const* what) {
        layout::LayoutCheckCounts const now = layout::layout_check_counts();
        if (now.differed != before.differed)
            test::fail(std::string("a layout with kept boxes differs from a whole one: ") + what, __FILE__, __LINE__);
        return now.compared - before.compared;
    };

    // One element's change moves boxes and another's, in the same restyle,
    // only gives it something to paint: the inline box that paints it is new.
    {
        layout::LayoutCheckCounts const before = layout::layout_check_counts();
        LaidOutPage laid(R"HTML(<!DOCTYPE html><head><style>
#x:dir(rtl) + span { background-color: lime }
#outer { direction: ltr }
</style></head><body><div style="display: flex"><div>beside</div></div>
<div id=outer><div><div id=x></div><span>lime once the direction turns</span></div></div></body>)HTML");
        Page& page = *laid.page;
        page.eval("var outer = document.getElementById('outer'); outer.offsetTop; outer.setAttribute('dir', 'rtl');");
        CHECK(page.number("outer.offsetHeight") > 0);
        CHECK(compared_alike(before, "a background that came with a change of direction") >= 2);
        CHECK_EQ(page.console, "");
    }

    // A ::first-letter style that a container query turns on is handed down
    // to the block the first line starts in, which is not computed again.
    {
        layout::LayoutCheckCounts const before = layout::layout_check_counts();
        LaidOutPage laid(R"HTML(<!DOCTYPE html><head><style>
.box { container-type: inline-size }
@container (min-width: 400px) { #wide::first-letter { color: green; font-size: 2em } }
@container (min-width: 400px) { #lined::first-line { color: green } }
</style></head><body><div style="display: flex"><div>beside</div></div>
<div id=wide class=box style="width: 300px"><div class=box style="width: 300px">First letter of the block inside.</div></div>
<div id=lined class=box style="width: 300px"><div class=box style="width: 300px">First line of the block inside.</div></div></body>)HTML");
        Page& page = *laid.page;
        page.eval("var wide = document.getElementById('wide'), lined = document.getElementById('lined'); document.body.offsetTop;"
                  "wide.style.width = '400px'; lined.style.width = '400px';");
        CHECK_EQ(page.number("wide.offsetWidth"), 400);
        page.eval("wide.style.width = '300px'; lined.style.width = '300px';");
        CHECK_EQ(page.number("wide.offsetWidth"), 300);
        CHECK(compared_alike(before, "a first letter handed down by a container query") >= 3);
        CHECK_EQ(page.console, "");
    }

    // A table whose borders collapse makes each cell's style anew at every
    // layout, with the borders the cell draws; one made where an earlier
    // one stood is not that one. (Where the styles come to stand is the
    // allocator's to say, and the earlier ones are freed on another thread:
    // the cells change their borders often enough that it comes about.)
    // Then cells come and go too.
    {
        layout::LayoutCheckCounts const before = layout::layout_check_counts();
        std::string rows;
        for (int row = 0; row < 4; ++row)
            rows += "<tr><td>a</td><td>b</td><td>c</td><td>d</td></tr>";
        LaidOutPage laid("<!DOCTYPE html><head><style>table { border-collapse: collapse } td { border: 1pt solid; padding: 0 }</style></head>"
                         "<body><div style=\"display: flex\"><div>beside</div></div><table id=t>"
            + rows + "</table></body>");
        Page& page = *laid.page;
        page.eval(R"JS(var t = document.getElementById('t'), cells = t.querySelectorAll('td'), tallest = 0;
for (var i = 0; i < 600; ++i) {
    cells[(i * 7) % cells.length].style.borderTopWidth = (1 + i % 3) + 'pt';
    if (i >= 400 && i % 3 == 0) {
        var other = cells[(i * 5 + 3) % cells.length];
        other.style.display = other.style.display ? '' : 'none';
    }
    tallest = Math.max(tallest, t.offsetHeight);
})JS");
        CHECK(page.number("tallest") > 0);
        CHECK(compared_alike(before, "a table whose borders collapse, as its cells change") >= 600);
        CHECK_EQ(page.console, "");
    }
}

// A layout after a small change lays out the boxes around the change and
// takes the rest, however many such layouts came before it: the boxes a
// layout took are still there for the next. And the boxes kept for rows
// that have left the page do not stay as rows keep coming and going.
void test_small_layouts_stay_small()
{
    std::string rows;
    for (int i = 0; i < 400; ++i)
        rows += "<div class=row><div class=cell><span>one</span></div><div class=cell><span>two</span></div><div class=cell>three</div></div>";
    LaidOutPage laid("<!DOCTYPE html><head><style>body { margin: 0 } .row { display: flex } .cell { flex: 1; overflow: hidden }</style></head>"
                     "<body><div id=list>"
        + rows + "</div></body>");
    Page& page = *laid.page;
    page.eval("var list = document.getElementById('list'), rows = list.children; document.body.offsetHeight;");
    std::uint64_t const whole = layout::last_layout_counts().laid_out;
    CHECK(whole >= 1600);
    // One row's words change, twenty-four times over, a layout after each.
    std::uint64_t most = 0;
    for (int i = 0; i < 24; ++i) {
        page.eval("rows[" + std::to_string(i * 7) + "].firstChild.firstChild.firstChild.data = 'changed " + std::to_string(i)
            + "'; document.body.offsetHeight;");
        most = std::max(most, layout::last_layout_counts().laid_out);
    }
    CHECK(most > 0);
    CHECK(most <= 12);

    // Fifty rows leave and fifty come, forty times: what is kept stays
    // within a few times what the page holds.
    std::size_t const kept_at_first = (*laid.slot)->kept_boxes();
    CHECK(kept_at_first >= 1600);
    std::size_t most_kept = 0;
    for (int round = 0; round < 40; ++round) {
        page.eval("for (var i = 0; i < 50; ++i) { list.removeChild(list.firstChild); list.appendChild(list.lastChild.cloneNode(true)); }"
                  "document.body.offsetHeight;");
        most_kept = std::max(most_kept, (*laid.slot)->kept_boxes());
    }
    CHECK_EQ(page.number("rows.length"), 400);
    CHECK(most_kept < 3 * kept_at_first + 1024);
    CHECK_EQ(page.console, "");
}

// The alignment properties as a script reads and writes them (css-align-3):
// each value in its shortest form, the place- shorthands sharing their
// values out, longhands that a shorthand can say written back as it, and
// the gutters' old names.
void test_alignment_properties()
{
    LaidOutPage laid(R"HTML(<!DOCTYPE html><head><style id=st>#d { height: 10px }</style></head>
<body><div id=p style="justify-items: legacy center"><div id=d></div></div><div id=e></div></body>)HTML");
    Page& page = *laid.page;
    page.eval("var d = document.getElementById('d'), e = document.getElementById('e'), cs = getComputedStyle(d);");
    CHECK_EQ(page.string("d.style.alignSelf = 'first baseline'; d.style.alignSelf"), "baseline");
    CHECK_EQ(page.string("d.style.justifyItems = 'left legacy'; d.style.justifyItems"), "legacy left");
    CHECK_EQ(page.string("d.style.alignContent = 'unsafe end'; cs.alignContent"), "unsafe end");
    CHECK_EQ(page.string("d.style.alignItems = 'anchor-center'; d.style.alignItems = 'left'; d.style.alignItems"), "");
    CHECK_EQ(page.string("d.style.justifySelf = 'safe anchor-center'; cs.justifySelf"), "safe anchor-center");
    // A shorthand's parts, and its text from them.
    CHECK_EQ(page.string("e.style.placeItems = 'normal legacy right'; e.style.alignItems + '|' + e.style.justifyItems"), "normal|legacy right");
    CHECK_EQ(page.string("e.style.placeContent = 'baseline'; e.style.alignContent + '|' + e.style.justifyContent + '|' + e.style.placeContent"),
        "baseline|start|baseline start");
    CHECK_EQ(page.string("e.style.placeSelf = 'center center'; e.style.placeSelf"), "center");
    CHECK_EQ(page.string("e.style.cssText = 'align-self: end; justify-self: end'; e.style.placeSelf + '|' + e.style.cssText"), "end|place-self: end;");
    CHECK_EQ(page.string("e.style.cssText = 'row-gap: 10px; column-gap: normal'; e.style.cssText"), "gap: 10px normal;");
    CHECK_EQ(page.string("e.style.cssText = 'row-gap: 10px; column-gap: 10px !important'; e.style.cssText"), "row-gap: 10px; column-gap: 10px !important;");
    // The style attribute keeps the declarations one by one.
    CHECK_EQ(page.string("e.style.cssText = ''; e.style.rowGap = '0'; e.style.columnGap = '0'; e.getAttribute('style') + '|' + e.style.gap"),
        "row-gap: 0; column-gap: 0;|0px");
    CHECK_EQ(page.string("e.style.cssText = 'grid-gap: 3px 4px'; e.style.gap + '|' + e.style.cssText + '|' + e.style.getPropertyValue('grid-row-gap')"),
        "3px 4px|gap: 3px 4px;|3px");
    // justify-items: legacy, the initial value, is the parent's where that
    // carries the word, and follows it when it changes.
    CHECK_EQ(page.string("d.style.cssText = ''; cs.justifyItems"), "legacy center");
    CHECK_EQ(page.string("document.getElementById('p').style.justifyItems = 'legacy left'; cs.justifyItems"), "legacy left");
    CHECK_EQ(page.string("document.getElementById('p').style.justifyItems = 'left'; cs.justifyItems"), "normal");
    // A style element's `disabled` is its sheet's.
    CHECK(page.boolean("var st = document.getElementById('st'); st.disabled === false && d.offsetHeight === 10"));
    CHECK(page.boolean("st.disabled = true, st.sheet.disabled === true && st.disabled === true && !st.hasAttribute('disabled') && d.offsetHeight === 0"));
}

// The CSS object model's sheets (CSSOM §6), as the style-in-script
// libraries use them: emotion and styled-components put a page's whole
// style in through insertRule on a <style> they made, and find its sheet
// in document.styleSheets by ownerNode.
void test_a_declaration_block_holds_longhands()
{
    LaidOutPage laid(R"HTML(<!DOCTYPE html><head><style id=st>
#a { background: #fff; border: 1px solid red; font: italic bold 12px/1.5 Arial, sans-serif; margin: 0 auto }
#b { border: 1px; border-top: 1px }
#c { margin: var(--m); color: red; color: blue }
#d { transition: opacity .3s ease-in, top 1s; flex: 1; columns: auto 3; list-style: square inside; outline: 0 }
</style></head><body><div id=a>a</div><div id=e>e</div></body>)HTML");
    Page& page = *laid.page;
    page.eval("var rules = document.getElementById('st').sheet.cssRules; var e = document.getElementById('e');");
    // A shorthand is read as what it gives each longhand (CSSOM §6.6.1).
    CHECK_EQ(page.string("[rules[0].style.backgroundColor, rules[0].style.getPropertyValue('background-image'), rules[0].style.borderTopWidth,"
                         " rules[0].style.borderLeftStyle, rules[0].style.borderBottomColor, rules[0].style.fontSize, rules[0].style.lineHeight,"
                         " rules[0].style.fontFamily, rules[0].style.fontWeight, rules[0].style.marginLeft, rules[0].style.marginTop].join('|')"),
        "rgb(255, 255, 255)|none|1px|solid|red|12px|1.5|Arial, sans-serif|bold|auto|0px");
    // length and item() count longhands, each once, and name no shorthand.
    CHECK(page.boolean("(function () { var names = Array.from(rules[0].style); return names.length === rules[0].style.length"
                       " && names.indexOf('background') < 0 && names.indexOf('border') < 0 && names.indexOf('background-color') >= 0"
                       " && names.indexOf('border-image-source') >= 0 && names.indexOf('font-variant-caps') >= 0 && new Set(names).size === names.length; })()"));
    CHECK(page.boolean("0 in rules[0].style && !(999 in rules[0].style) && Array.prototype.indexOf.call(rules[0].style, 'margin-top') >= 0"));
    // The block's text says a shorthand wherever one says its longhands.
    CHECK_EQ(page.string("rules[0].style.cssText"),
        "background: rgb(255, 255, 255); border: 1px solid red; font: italic bold 12px / 1.5 Arial, sans-serif; margin: 0px auto;");
    CHECK_EQ(page.string("rules[1].style.cssText + '|' + rules[1].style.border + '|' + rules[1].style.length"), "border: 1px;|1px|17");
    // A property set twice is held once, where it was last set; a
    // shorthand waiting on a var() gives its longhands nothing to read.
    CHECK_EQ(page.string("[rules[2].style.length, rules[2].style.color, rules[2].style.marginTop, rules[2].style.margin, rules[2].style.cssText].join('|')"),
        "5|blue||var(--m)|margin: var(--m); color: blue;");
    CHECK_EQ(page.string("[rules[3].style.transitionProperty, rules[3].style.transitionDuration, rules[3].style.transitionTimingFunction,"
                         " rules[3].style.transitionDelay, rules[3].style.flexGrow, rules[3].style.flexShrink, rules[3].style.flexBasis,"
                         " rules[3].style.columnWidth, rules[3].style.columnCount, rules[3].style.columns, rules[3].style.listStyleType,"
                         " rules[3].style.listStylePosition, rules[3].style.listStyleImage, rules[3].style.listStyle, rules[3].style.outlineWidth].join('|')"),
        "opacity, top|0.3s, 1s|ease-in, ease|0s, 0s|1|1|0%|auto|3|3|square|inside|none|inside square|0px");
    // A longhand set over a shorthand takes its place in it; the others stay.
    CHECK_EQ(page.string("e.style.border = '1px solid red'; e.style.borderTopWidth = '2px';"
                         " [e.style.borderTopWidth, e.style.borderRightWidth, e.style.borderTopStyle, e.style.border, e.style.borderWidth, e.style.cssText].join('|')"),
        "2px|1px|solid||2px 1px 1px|border-width: 2px 1px 1px; border-style: solid; border-color: red; border-image: none;");
    CHECK_EQ(page.string("getComputedStyle(e).borderTopWidth + '|' + getComputedStyle(e).borderLeftWidth + '|' + getComputedStyle(e).borderLeftStyle"), "2px|1px|solid");
    // A shorthand set takes the place of its longhands; removed, it takes them all.
    CHECK_EQ(page.string("e.style.cssText = 'margin-top: 5px; color: red'; e.style.margin = '1px 2px'; [e.style.marginTop, e.style.length, e.style.cssText].join('|')"),
        "1px|5|margin: 1px 2px; color: red;");
    CHECK_EQ(page.string("e.style.removeProperty('margin') + '|' + e.style.cssText + '|' + e.style.marginLeft"), "1px 2px|color: red;|");
    CHECK_EQ(page.string("e.style.cssText = 'border: 1px solid red'; e.style.removeProperty('border-top-color'); e.style.borderRightColor + '|' + e.style.borderTopColor + '|' + e.style.length"),
        "red||16");
    // `all` is every property but two, and is written as itself.
    CHECK_EQ(page.string("e.style.cssText = 'direction: rtl; all: unset'; [e.style.cssText, e.style.color, e.style.direction, e.style.length > 300].join('|')"),
        "direction: rtl; all: unset;|unset|rtl|true");
    // Importance is the longhands'.
    CHECK_EQ(page.string("e.style.cssText = 'margin: 1px !important; padding-top: 1px !important; padding-left: 1px';"
                         " [e.style.getPropertyPriority('margin'), e.style.getPropertyPriority('margin-left'), e.style.getPropertyPriority('padding')].join('|')"),
        "important|important|");
    // Where the declarations are kept, what was written stays as written.
    CHECK_EQ(page.string("e.style.cssText = ''; e.style.font = '12px Arial'; e.style.color = '#FFF'; e.getAttribute('style') + '|' + e.style.color"),
        "font: 12px Arial; color: #FFF;|rgb(255, 255, 255)");
}

void test_cssom_sheets()
{
    LaidOutPage laid(R"HTML(<!DOCTYPE html><head><style id=st>p { color: red } @media (min-width: 1px) { #q { color: blue } }</style></head>
<body><p id=p>p</p><div id=q>q</div><div id=t>t</div><div id=u>u</div><div id=v>v</div></body>)HTML");
    Page& page = *laid.page;
    auto const color = [&](std::string_view id) { return page.string("getComputedStyle(document.getElementById('" + std::string(id) + "')).color"); };
    // A sheet's rules as written.
    CHECK_EQ(page.string("(function () { var s = document.getElementById('st').sheet; var r = s.cssRules; return [s === document.styleSheets[0], document.styleSheets.length, r.length, r[0].selectorText, r[0].style.color, r[0].type, r[1].media.mediaText, r[1].cssRules[0].cssText, r[0].parentStyleSheet === s, r[0] === r.item(0)].join('|'); })()"),
        "true|1|2|p|red|1|(min-width: 1px)|#q { color: blue; }|true|true");
    CHECK_EQ(color("p"), "rgb(255, 0, 0)");
    // emotion's speedy path: a new <style>, rules through insertRule.
    CHECK_EQ(page.string("(function () { var tag = document.createElement('style'); document.head.appendChild(tag); var sheet; for (var i = 0; i < document.styleSheets.length; i++) if (document.styleSheets[i].ownerNode === tag) sheet = document.styleSheets[i]; sheet.insertRule('#t { color: rgb(1, 2, 3) }', sheet.cssRules.length); sheet.insertRule('.x, #u { color: rgb(4, 5, 6) }', sheet.cssRules.length); return [sheet === tag.sheet, sheet.cssRules.length, tag.textContent].join('|'); })()"),
        "true|2|");
    CHECK_EQ(color("t"), "rgb(1, 2, 3)");
    CHECK_EQ(color("u"), "rgb(4, 5, 6)");
    // A rule's style written through, a rule deleted, a sheet disabled.
    CHECK(page.boolean("(function () { var s = document.styleSheets[1]; s.cssRules[0].style.setProperty('color', 'rgb(7, 8, 9)'); return s.cssRules[0].cssText === '#t { color: rgb(7, 8, 9); }'; })()"));
    CHECK_EQ(color("t"), "rgb(7, 8, 9)");
    page.string("String(document.styleSheets[1].deleteRule(1))");
    CHECK_EQ(color("u"), "rgb(0, 0, 0)");
    page.string("String(document.styleSheets[0].disabled = true)");
    CHECK_EQ(color("p"), "rgb(0, 0, 0)");
    page.string("String(document.styleSheets[0].disabled = false)");
    CHECK_EQ(color("p"), "rgb(255, 0, 0)");
    // The object model's errors.
    CHECK(page.throws("document.styleSheets[1].insertRule('#t {', 0); document.styleSheets[1].insertRule('p:bogus { color: red }')").starts_with("SyntaxError"));
    CHECK(page.throws("document.styleSheets[1].deleteRule(99)").starts_with("IndexSizeError"));
    CHECK(page.throws("document.styleSheets[1].insertRule('p { }', 99)").starts_with("IndexSizeError"));
    CHECK(page.throws("document.styleSheets[1].insertRule('@import url(x.css);', 1)").starts_with("HierarchyRequestError"));
    // A constructed sheet, adopted onto the document.
    CHECK(page.boolean("(function () { var s = new CSSStyleSheet(); s.replaceSync('#v { color: rgb(10, 11, 12) }'); document.adoptedStyleSheets = [s]; return document.adoptedStyleSheets[0] === s && s.cssRules.length === 1 && s.ownerNode === null; })()"));
    CHECK_EQ(color("v"), "rgb(10, 11, 12)");
    CHECK(page.throws("document.styleSheets[0].replaceSync('p {}')").starts_with("NotAllowedError"));
    CHECK(page.throws("document.adoptedStyleSheets = [document.styleSheets[0]]").starts_with("NotAllowedError"));
    // The array is observable: push() and splice() adopt as assignment does,
    // and it is the same array each time.
    CHECK(page.boolean("(function () { var s = new CSSStyleSheet(); s.replaceSync('#v { color: rgb(30, 31, 32) }'); window.pushed = s; document.adoptedStyleSheets.push(s); return Array.isArray(document.adoptedStyleSheets) && document.adoptedStyleSheets === document.adoptedStyleSheets && document.adoptedStyleSheets.length === 2; })()"));
    CHECK_EQ(color("v"), "rgb(30, 31, 32)");
    CHECK(page.throws("document.adoptedStyleSheets.push({})").starts_with("TypeError"));
    page.string("String(document.adoptedStyleSheets.splice(1, 1))");
    CHECK_EQ(color("v"), "rgb(10, 11, 12)");
    // A name with escapes reads back with them (CSSOM "serialize an
    // identifier"), and a constructed sheet written again from its rules
    // still matches what it matched: `.e-\[1px\]` written as `.e-[1px]`
    // would read back as an attribute selector.
    CHECK_EQ(page.string(R"JS((function () {
        var s = new CSSStyleSheet();
        s.replaceSync('.e-\\[1px\\] { color: rgb(20, 21, 22) } #\\31 x { color: red } .a\\:b { color: red }');
        document.adoptedStyleSheets = [s];
        s.insertRule('.z { color: blue }', 0);
        var e = document.createElement('i');
        e.className = 'e-[1px]';
        document.body.appendChild(e);
        return [s.cssRules[1].selectorText, s.cssRules[2].selectorText, s.cssRules[3].selectorText, getComputedStyle(e).color].join('|');
    })())JS"),
        R"(.e-\[1px\]|#\31 x|.a\:b|rgb(20, 21, 22))");
    // Rewriting a <style>'s text replaces what the object model made of it.
    page.string("String(document.getElementById('st').sheet.insertRule('#q { color: rgb(13, 14, 15) }', 2))");
    CHECK_EQ(color("q"), "rgb(13, 14, 15)");
    page.string("String(document.getElementById('st').textContent = '#q { color: rgb(16, 17, 18) }')");
    CHECK_EQ(color("q"), "rgb(16, 17, 18)");
    CHECK_EQ(page.string("String(document.getElementById('st').sheet.cssRules.length)"), "1");
    // Nesting through the object model.
    CHECK_EQ(page.string("(function () { var s = new CSSStyleSheet(); s.replaceSync('.a { color: red; & .b { color: blue } }'); var r = s.cssRules[0]; return [r.cssRules.length, r.cssRules[0].selectorText, r.cssRules[0].parentRule === r].join('|'); })()"),
        "1|& .b|true");
    CHECK_EQ(page.console, "");
}

// offsetParent, offsetTop and offsetLeft (CSSOM View §7): the nearest
// ancestor in the flat tree that holds absolutely positioned boxes and is
// not inside a shadow tree the element is outside of; offsets from that
// box's padding edge. What a script placing a popup beside its trigger
// reads before it writes left and top.
void test_offset_parent()
{
    LaidOutPage laid(R"HTML(<!DOCTYPE html><body style="margin:0">
<div id=header style="position:fixed; top:0; left:0; right:0; height:50px; border:3px solid black">
  <div id=row style="margin-left:400px; width:100px; height:40px"><div id=host></div><div id=closed></div></div>
</div>
<div id=rel style="position:relative; margin-top:100px; margin-left:20px; padding:7px; border:5px solid black; width:300px">
  <div id=plain style="height:10px"></div><div id=inner style="height:20px"></div>
  <div id=moved style="transform:translate(10px, 10px); height:30px"><div id=within style="position:absolute; left:4px; top:6px; width:5px; height:5px"></div></div>
  <table id=table style="border-spacing:0"><tr><td id=cell style="padding:0"><div id=incell style="height:5px"></div><div id=incellrel style="position:relative; height:5px"></div></td></tr></table>
  <div id=gone style="display:none"><div id=ingone></div></div>
  <div><span id=inl></span></div>
</div>
<div id=fix style="position:fixed; top:300px; left:0; width:10px; height:10px"></div>
<script>
  var host = document.getElementById('host');
  var open = host.attachShadow({ mode: 'open' });
  open.innerHTML = '<div id=popup style="position:absolute; left:120px; top:30px; width:10px; height:10px"></div><div id=posd style="position:relative"><slot></slot></div>';
  host.innerHTML = '<span id=slotted style="display:block; height:4px"></span>';
  var closedRoot = document.getElementById('closed').attachShadow({ mode: 'closed' });
  closedRoot.innerHTML = '<div id=shut style="position:relative"><slot></slot></div>';
  document.getElementById('closed').innerHTML = '<span id=light style="display:block; height:4px"></span>';
  window.popup = open.getElementById('popup');
  window.posd = open.getElementById('posd');
  function id(e) { return e === null ? 'null' : e.id || e.localName; }
  function at(name) { var e = typeof name === 'string' ? document.getElementById(name) : name; return id(e.offsetParent) + ' ' + e.offsetLeft + ',' + e.offsetTop; }
</script></body>)HTML");
    Page& page = *laid.page;
    // The root, the body and a fixed box have none; nor has a box that is
    // not drawn.
    CHECK_EQ(page.string("[id(document.documentElement.offsetParent), id(document.body.offsetParent), id(document.getElementById('fix').offsetParent), id(document.getElementById('header').offsetParent), id(document.getElementById('ingone').offsetParent), id(document.getElementById('gone').offsetParent)].join()"), "null,null,null,null,null,null");
    // With none, the offsets are the page's; the body's own are 0.
    CHECK_EQ(page.string("[document.getElementById('fix').offsetLeft, document.getElementById('fix').offsetTop, document.body.offsetLeft, document.body.offsetTop].join()"), "0,300,0,0");
    // A positioned ancestor, from its padding edge: the border (5) is not
    // counted, the padding (7) is.
    CHECK_EQ(page.string("at('rel')"), "body 20,100");
    CHECK_EQ(page.string("at('plain')"), "rel 7,7");
    CHECK_EQ(page.string("at('inner')"), "rel 7,17");
    // A transformed box holds its absolutely positioned boxes too.
    CHECK_EQ(page.string("at('within')"), "moved 4,6");
    // A table or a cell, around a box that is not positioned only.
    CHECK_EQ(page.string("id(document.getElementById('incell').offsetParent)"), "cell");
    CHECK_EQ(page.string("id(document.getElementById('cell').offsetParent)"), "table");
    CHECK_EQ(page.string("id(document.getElementById('incellrel').offsetParent)"), "rel");
    // Inside an open shadow tree under a fixed header: the header, whose
    // border is 3 px — where a library placing the popup measures from.
    CHECK_EQ(page.string("at(popup)"), "header 120,30");
    CHECK_EQ(page.string("id(posd.offsetParent)"), "header");
    // A slotted box does not see the positioned box around its slot,
    // whether the tree it was slotted into is open or closed.
    CHECK_EQ(page.string("id(document.getElementById('slotted').offsetParent)"), "header");
    CHECK_EQ(page.string("id(document.getElementById('light').offsetParent)"), "header");
    // An inline host's box is its shadow tree's text.
    CHECK(page.boolean("(function () { var h = document.getElementById('inl'); h.attachShadow({ mode: 'closed' }).innerHTML = '<span>text</span>'; var r = h.getBoundingClientRect(); return r.width > 10 && r.height > 5 && h.offsetParent.id === 'rel' && h.offsetLeft === 7 && h.offsetWidth > 10; })()"));
    CHECK_EQ(page.console, "");
}

// isolation, perspective, contain and will-change: their computed values (a
// box without them answers the initial value, never an empty string — a
// script asking `perspective !== 'none'` is asking whether the box holds
// its positioned descendants), and what each does to the boxes inside.
void test_containing_properties()
{
    LaidOutPage laid(R"HTML(<!DOCTYPE html><body style="margin:0">
<div id=plain></div>
<div id=all style="isolation:isolate; perspective:500px; contain:layout paint; will-change:transform, opacity"></div>
<div id=strict style="contain:strict"></div><div id=content style="contain:content"></div>
<div id=sized style="contain:inline-size style"></div>
<div id=bad style="contain:size inline-size; perspective:-1px; will-change:auto, transform; isolation:none"></div>
<div id=p style="perspective:100px; margin-left:30px; width:50px; height:20px"><div id=pa style="position:absolute; left:1px; top:2px; width:5px; height:5px"></div></div>
<div id=c style="contain:layout; margin-left:40px; width:50px; height:20px"><div id=ca style="position:absolute; left:1px; top:2px; width:5px; height:5px"></div></div>
<div id=w style="will-change:transform; margin-left:50px; width:50px; height:20px"><div id=wa style="position:absolute; left:1px; top:2px; width:5px; height:5px"></div></div>
<div id=o style="will-change:opacity; margin-left:60px; width:50px; height:20px"><div id=oa style="position:absolute; left:1px; top:2px; width:5px; height:5px"></div></div>
<script>
  function read(id) { var s = getComputedStyle(document.getElementById(id)); return [s.isolation, s.perspective, s.contain, s.willChange].join(' | '); }
  function left(id) { return document.getElementById(id).getBoundingClientRect().left; }
</script></body>)HTML");
    Page& page = *laid.page;
    CHECK_EQ(page.string("read('plain')"), "auto | none | none | auto");
    CHECK_EQ(page.string("read('all')"), "isolate | 500px | layout paint | transform, opacity");
    CHECK_EQ(page.string("[getComputedStyle(document.getElementById('strict')).contain, getComputedStyle(document.getElementById('content')).contain, getComputedStyle(document.getElementById('sized')).contain].join()"), "strict,content,inline-size style");
    // Each of these is invalid and leaves the initial value.
    CHECK_EQ(page.string("read('bad')"), "auto | none | none | auto");
    CHECK(page.boolean("CSS.supports('perspective', '10px') && CSS.supports('isolation', 'isolate') && CSS.supports('contain', 'paint') && CSS.supports('will-change', 'scroll-position')"));
    CHECK(page.boolean("!CSS.supports('perspective', '10%') && !CSS.supports('isolation', 'yes') && !CSS.supports('contain', 'paint paint') && !CSS.supports('will-change', 'will-change')"));
    // A perspective, layout containment and a transform about to change
    // each hold the absolutely positioned box inside; an opacity about to
    // change does not, and that box is placed against the page.
    CHECK_EQ(page.string("[left('pa'), left('ca'), left('wa'), left('oa')].join()"), "31,41,51,1");
    CHECK_EQ(page.string("[document.getElementById('pa').offsetParent.id, document.getElementById('ca').offsetParent.id, document.getElementById('wa').offsetParent.id, document.getElementById('oa').offsetParent.localName].join()"), "p,c,w,body");
    CHECK_EQ(page.console, "");
}

void test_display_contents_geometry()
{
    // CSS Display 3 §2.5: the element has no box, so no rects, no offset
    // size and no offset parent; its child is laid out as its parent's,
    // 200 wide at the parent's corner (not 500 wide inside a border and
    // padding), and still inherits from it. An <img> computes to none
    // (Appendix B), a <button> does not. The DOM is as written.
    LaidOutPage laid(R"HTML(<!DOCTYPE html><body style="margin:0"><div id=outer style="width:200px">
<div id=c style="display:contents; border:10px solid red; padding:20px; width:500px; color:rgb(0, 128, 0)"><p id=p style="margin:0; height:30px">text</p></div>
<span id=s style="display:contents; border:5px solid red">inline text</span>
<img id=i style="display:contents" width=10 height=10><button id=b style="display:contents">label</button>
</div></body>)HTML");
    Page& page = *laid.page;
    CHECK(page.boolean("CSS.supports('display', 'contents') && CSS.supports('display: contents') && CSS.supports('(display: contents)')"));
    CHECK_EQ(page.string("getComputedStyle(document.getElementById('c')).display"), "contents");
    CHECK_EQ(page.string("getComputedStyle(document.getElementById('p')).color"), "rgb(0, 128, 0)");
    CHECK_EQ(page.string("(function () { var r = document.getElementById('c').getBoundingClientRect(); return [r.x, r.y, r.width, r.height].join(); })()"), "0,0,0,0");
    CHECK_EQ(page.string("(function () { var c = document.getElementById('c'); return [c.getClientRects().length, c.offsetWidth, c.offsetHeight, c.offsetParent === null, c.checkVisibility()].join(); })()"), "0,0,0,true,false");
    CHECK_EQ(page.string("(function () { var r = document.getElementById('p').getBoundingClientRect(); return [r.x, r.y, r.width, r.height].join(); })()"), "0,0,200,30");
    CHECK(page.boolean("document.getElementById('p').offsetParent === document.body"));
    CHECK_EQ(page.string("(function () { var s = document.getElementById('s'); return [s.getClientRects().length, s.offsetWidth, s.offsetParent === null].join(); })()"), "0,0,true");
    CHECK_EQ(page.string("getComputedStyle(document.getElementById('i')).display"), "none");
    CHECK_EQ(page.string("getComputedStyle(document.getElementById('b')).display"), "contents");
    CHECK(page.boolean("document.getElementById('p').parentNode === document.getElementById('c') && document.getElementById('c').parentNode.id === 'outer'"));
    CHECK_EQ(page.console, "");

    // On the root it computes to block (§2.8).
    LaidOutPage root(R"HTML(<!DOCTYPE html><html style="display:contents"><body></body></html>)HTML");
    CHECK_EQ(root.page->string("getComputedStyle(document.documentElement).display"), "block");
}

void test_form_controls_without_a_host()
{
    auto page = loaded(R"HTML(<!DOCTYPE html><form id=f action="/go" method=POST><input id=t name=t value=init><input id=c type=checkbox name=c checked>
<select id=sel name=s><option value=a>A</option><option value=b selected>B</option><option>C</option></select>
<textarea id=ta name=ta>default text</textarea><button id=btn>Go</button></form>)HTML");
    // (Named access on the window — a bare `t` for the element with that
    // id — is not written; the ids are looked up.)
    page->eval("var f = document.getElementById('f'), t = document.getElementById('t'), c = document.getElementById('c'), sel = document.getElementById('sel'), ta = document.getElementById('ta'), btn = document.getElementById('btn');");
    CHECK_EQ(page->string("t.value + '|' + t.defaultValue + '|' + t.type + '|' + t.name"), "init|init|text|t");
    page->eval("t.value = 'typed';");
    CHECK_EQ(page->string("t.value + '|' + t.getAttribute('value')"), "typed|init");
    CHECK(page->boolean("c.checked === true && c.defaultChecked === true && c.value === 'on'"));
    page->eval("c.checked = false;");
    CHECK(page->boolean("c.checked === false && c.hasAttribute('checked')"));
    CHECK_EQ(page->string("sel.value + sel.selectedIndex + sel.options.length + sel.length + sel.options[2].value + sel.options[2].text + sel.type"), "b133CCselect-one");
    page->eval("sel.selectedIndex = 2;");
    CHECK_EQ(page->string("sel.value + '|' + sel.options[2].selected + '|' + sel.options[1].selected + '|' + sel.selectedOptions.length"), "C|true|false|1");
    page->eval("sel.value = 'a';");
    CHECK_EQ(page->number("sel.selectedIndex"), 0);
    // Options with one value between them are each their own choice, and the
    // collection of them is one an index can be written to.
    page->eval("var two = document.createElement('select'); two.innerHTML = '<option value=x>1<option value=x>2<optgroup label=g><option>3</optgroup>';");
    page->eval("two.selectedIndex = 1;");
    CHECK_EQ(page->string("two.value + two.selectedIndex + two.selectedOptions[0].text"), "x12");
    CHECK_EQ(page->string("Object.prototype.toString.call(two.options) + two.options.length + two.options.selectedIndex"), "[object HTMLOptionsCollection]31");
    page->eval("two.options[3] = new Option('4', 'four', false, true);");
    CHECK_EQ(page->string("two.value + two.length + two.options[3].index"), "four43");
    page->eval("two.options[0] = null; two.options.length = 2;");
    CHECK_EQ(page->string("[...two.options].map(o => o.text).join() + two.selectedIndex"), "2,30");
    // Several at once, let go of one by one.
    page->eval("two.multiple = true; two.options[0].selected = true; two.options[1].selected = true;");
    CHECK_EQ(page->number("two.selectedOptions.length"), 2);
    page->eval("two.options[0].selected = false;");
    CHECK_EQ(page->string("[...two.selectedOptions].map(o => o.text).join()"), "3");
    page->eval("two.options[1].selected = false;");
    CHECK_EQ(page->string("two.selectedIndex + two.value"), "-1");
    // An output's value is its text, and a reset puts back what it had.
    page->eval("var o = document.createElement('output'); f.append(o); o.textContent = 'was'; o.value = 'is';");
    CHECK_EQ(page->string("o.textContent + o.defaultValue + o.type"), "iswasoutput");
    page->eval("f.reset(); o.remove();");
    CHECK_EQ(page->string("o.value"), "was");
    page->eval("sel.value = 'a';");
    // Meters and progress bars answer with numbers held within their ends.
    page->eval("var m = document.createElement('meter'); m.min = 10; m.max = 20; m.setAttribute('value', '30'); m.low = 5;");
    CHECK_EQ(page->string("[m.value, m.low, m.high, m.optimum].join()"), "20,10,20,15");
    page->eval("var g = document.createElement('progress');");
    CHECK_EQ(page->number("g.position"), -1);
    page->eval("g.max = 4; g.value = 1;");
    CHECK_EQ(page->number("g.position"), 0.25);
    CHECK_EQ(page->string("ta.value + '|' + ta.defaultValue + '|' + ta.textLength"), "default text|default text|12");
    page->eval("ta.value = 'new';");
    CHECK_EQ(page->string("ta.value + '|' + ta.textContent"), "new|default text");
    CHECK_EQ(page->string("f.method + '|' + f.action + '|' + f.elements.length + '|' + f.length + '|' + btn.type + '|' + (btn.form === f) + '|' + (t.form === f)"), "post|https://example.test/go|5|5|submit|true|true");
    CHECK(page->boolean("t.labels.length === 0 && t.validity.valid && t.checkValidity() && f.checkValidity()"));
    page->eval("var submitted = false; f.addEventListener('submit', function (e) { submitted = true; e.preventDefault(); }); f.requestSubmit();");
    CHECK(page->boolean("submitted"));
    page->eval("f.reset();");
    CHECK_EQ(page->string("t.value + '|' + c.checked + '|' + sel.value + '|' + ta.value"), "init|true|b|default text");
    CHECK(page->boolean("t.tabIndex === 0 && document.body.tabIndex === -1 && document.activeElement === document.body"));
    page->eval("var focus_log = []; t.addEventListener('focus', function () { focus_log.push('focus'); }); t.addEventListener('blur', function () { focus_log.push('blur'); }); t.focus();");
    CHECK(page->boolean("document.activeElement === t && focus_log.join() === 'focus'"));
    page->eval("t.blur();");
    CHECK(page->boolean("document.activeElement === document.body && focus_log.join() === 'focus,blur'"));
    CHECK_EQ(page->console, "");
}

void test_dom_parser_and_foreign_documents()
{
    auto page = loaded("<!DOCTYPE html><body></body>");
    page->eval("var parsed = new DOMParser().parseFromString('<p id=q>alpha <b>beta</b></p>', 'text/html');");
    CHECK_EQ(page->string("parsed.body.firstChild.textContent + '|' + parsed.readyState + '|' + parsed.URL"), "alpha beta|complete|https://example.test/dir/page.html");
    CHECK(page->boolean("parsed !== document && parsed.getElementById('q').ownerDocument === parsed && parsed.defaultView === null"));
    page->eval("var moved = document.body.appendChild(parsed.body.firstChild);");
    CHECK(page->boolean("moved.ownerDocument === document && moved.isConnected && parsed.body.childNodes.length === 0 && document.getElementById('q') === moved"));
    page->eval("var created = document.implementation.createHTMLDocument('T');");
    CHECK_EQ(page->string("created.title + '|' + created.body.tagName + '|' + created.documentElement.tagName"), "T|BODY|HTML");
    page->eval("var imported = document.importNode(created.body, true); var junk = []; for (var i = 0; i < 30; i++) junk.push('' + i);");
    CHECK(page->boolean("imported.ownerDocument === document && imported !== created.body && created.body.parentNode !== null"));
    CHECK_EQ(page->string("document.title"), "");
    page->eval("document.title = 'New Title';");
    CHECK_EQ(page->string("document.title + '|' + document.head.firstChild.tagName"), "New Title|TITLE");
    CHECK_EQ(page->string("document.compatMode + '|' + document.characterSet + '|' + document.contentType + '|' + document.doctype.name + '|' + document.documentURI"), "CSS1Compat|UTF-8|text/html|html|https://example.test/dir/page.html");
    CHECK_EQ(page->console, "");
}

void test_binary_data()
{
    auto page = loaded("<!DOCTYPE html><body></body>");
    // TextEncoder: UTF-8 out, a lone surrogate replaced, encodeInto's counts.
    CHECK_EQ(page->string("Array.from(new TextEncoder().encode('h\\u00e9\\ud83d\\ude00')).join()"), "104,195,169,240,159,152,128");
    CHECK_EQ(page->string("Array.from(new TextEncoder().encode('\\ud800x')).join()"), "239,191,189,120");
    CHECK(page->boolean("new TextEncoder().encoding === 'utf-8' && new TextEncoder().encode().length === 0 && new TextEncoder().encode(undefined).length === 0 && new TextEncoder().encode(12).length === 2 && new TextEncoder().encode('a') instanceof Uint8Array"));
    CHECK_EQ(page->string("(function () { var out = new Uint8Array(4); var r = new TextEncoder().encodeInto('a\\u00e9\\u20ac', out); return r.read + ':' + r.written + ':' + Array.from(out).join(); })()"), "2:3:97,195,169,0");
    // TextDecoder: labels, the BOM, streaming across chunks, fatal mode.
    CHECK_EQ(page->string("new TextDecoder().decode(new Uint8Array([104, 195, 169, 240, 159, 152, 128]))"), "h\xc3\xa9\xf0\x9f\x98\x80");
    CHECK_EQ(page->string("new TextDecoder().decode(new Uint8Array([0xEF, 0xBB, 0xBF, 0x41]))"), "A");
    CHECK_EQ(page->number("new TextDecoder('utf-8', { ignoreBOM: true }).decode(new Uint8Array([0xEF, 0xBB, 0xBF, 0x41])).length"), 2);
    CHECK_EQ(page->string("new TextDecoder().decode(new Uint8Array([0xC3, 0x28, 0xE2, 0x82]))"), "\xef\xbf\xbd(\xef\xbf\xbd");
    CHECK_EQ(page->string("(function () { var d = new TextDecoder(); return d.decode(new Uint8Array([0xE2, 0x82]), { stream: true }) + '|' + d.decode(new Uint8Array([0xAC]), { stream: true }) + '|' + d.decode(); })()"), "|\xe2\x82\xac|");
    CHECK_EQ(page->string("(function () { var d = new TextDecoder(); return d.decode(new Uint8Array([0xE2, 0x82]), { stream: true }) + '|' + d.decode(); })()"), "|\xef\xbf\xbd");
    CHECK(page->throws("new TextDecoder('utf-8', { fatal: true }).decode(new Uint8Array([0xFF]))").starts_with("TypeError"));
    CHECK(page->throws("new TextDecoder('bogus')").starts_with("RangeError"));
    CHECK(page->throws("new TextDecoder().decode('abc')").starts_with("TypeError"));
    CHECK(page->throws("TextDecoder.prototype.decode.call({}, new Uint8Array(1))").starts_with("TypeError"));
    CHECK_EQ(page->string("new TextDecoder('utf-16le').decode(new Uint8Array([0x3D, 0xD8, 0x00, 0xDE, 0x41, 0x00]))"), "\xf0\x9f\x98\x80" "A");
    CHECK_EQ(page->string("new TextDecoder('latin1').decode(new Uint8Array([0x80, 0xE9])) + '|' + new TextDecoder('latin1').encoding + '|' + new TextDecoder('UTF8').encoding"), "\xe2\x82\xac\xc3\xa9|windows-1252|utf-8");
    CHECK(page->boolean("(function () { var d = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true }); return d.fatal && d.ignoreBOM && d.encoding === 'utf-8' && new TextDecoder().decode() === '' && new TextDecoder().decode(new ArrayBuffer(0)) === '' && new TextDecoder().decode(new DataView(new Uint8Array([0x41]).buffer)) === 'A'; })()"));
    // Blob and File: parts of every kind, the type normalized, slices,
    // and the three readers through promises.
    CHECK(page->boolean("(function () { var b = new Blob(['ab', new Uint8Array([99]), new Blob(['d'])], { type: 'Text/Plain' }); return b.size === 4 && b.type === 'text/plain' && b.slice(1, 3).size === 2 && b.slice(-1, undefined, 'X').type === 'x' && new Blob().size === 0 && new Blob([], { type: 'a\\u00e9' }).type === '' && Object.prototype.toString.call(b) === '[object Blob]'; })()"));
    page->eval("var texts = []; var b = new Blob(['h\\u00e9', new Uint8Array([33])]); b.text().then(function (t) { texts.push(t); }); b.slice(0, 1).text().then(function (t) { texts.push(t); }); b.arrayBuffer().then(function (ab) { texts.push(ab.byteLength + ':' + new Uint8Array(ab).join()); }); b.bytes().then(function (u) { texts.push(u.constructor.name + u.length); });");
    CHECK_EQ(page->string("texts.join('|')"), "h\xc3\xa9!|h|4:104,195,169,33|Uint8Array4");
    CHECK(page->boolean("(function () { var f = new File(['x'], 'a.txt', { type: 'text/plain', lastModified: 5 }); return f instanceof Blob && f instanceof File && f.name === 'a.txt' && f.lastModified === 5 && f.size === 1 && f.type === 'text/plain' && Object.prototype.toString.call(f) === '[object File]' && typeof new File([], 'b').lastModified === 'number' && f.webkitRelativePath === ''; })()"));
    // Streams: a body is a byte stream, a stream is a body, Blob.stream(),
    // and a pipeline through a TransformStream and TextDecoderStream —
    // what a streaming page (Next.js's App Router) does first. The
    // interfaces are the engine's own JS, native to a page.
    page->eval("var streamed = []; (function () {"
               " var r = new Response('ab'); var s = r.body; streamed.push(s === r.body, s instanceof ReadableStream);"
               " s.getReader().read().then(function (x) { streamed.push('body:' + x.value.constructor.name + ':' + x.value.join()); });"
               " new Response(new ReadableStream({ start: function (c) { c.enqueue(new TextEncoder().encode('hi')); c.close(); } })).text().then(function (t) { streamed.push('text:' + t); });"
               " new Blob(['xyz']).stream().getReader().read().then(function (x) { streamed.push('blob:' + x.value.length); });"
               " var upper = new TransformStream({ transform: function (chunk, c) { c.enqueue(chunk.toUpperCase()); } });"
               " var out = new ReadableStream({ start: function (c) { c.enqueue(new TextEncoder().encode('pipe')); c.close(); } }).pipeThrough(new TextDecoderStream()).pipeThrough(upper);"
               " out.getReader().read().then(function (x) { streamed.push('piped:' + x.value); });"
               "})();");
    CHECK_EQ(page->string("streamed.slice(0, 2).concat(streamed.slice(2).sort()).join('|')"), "true|true|blob:3|body:Uint8Array:97,98|piped:PIPE|text:hi");
    CHECK(page->boolean("String(ReadableStream).indexOf('[native code]') > 0 && String(ReadableStream.prototype.getReader).indexOf('[native code]') > 0 && Object.getOwnPropertyDescriptor(ReadableStream.prototype, 'getReader').enumerable && ReadableStream.prototype[Symbol.toStringTag] === 'ReadableStream' && !Object.getOwnPropertyDescriptor(window, 'ReadableStream').enumerable"));
    CHECK(page->throws("new ReadableStreamDefaultController()").starts_with("TypeError"));
    CHECK(page->boolean("(function () { try { ReadableStream.prototype.getReader.call({}); return false; } catch (e) { return (e.stack || '').indexOf('streams') < 0; } })()"));
    CHECK(page->throws("new File(['x'])").starts_with("TypeError"));
    CHECK(page->throws("new Blob(5)").starts_with("TypeError"));
    CHECK(page->throws("Blob.prototype.slice.call({})").starts_with("TypeError"));
    // crypto.getRandomValues fills integer views in place and refuses the rest.
    CHECK(page->boolean("(function () { var a = new Uint8Array(64); var r = crypto.getRandomValues(a); var sum = 0; for (var i = 0; i < a.length; i++) sum += a[i]; var b = new Int32Array(2); crypto.getRandomValues(b); var c = new Uint8Array(new ArrayBuffer(8), 4, 2); crypto.getRandomValues(c); return r === a && sum > 0 && (b[0] !== 0 || b[1] !== 0) && c.length === 2; })()"));
    CHECK(page->throws("crypto.getRandomValues(new Float32Array(1))").starts_with("TypeMismatchError"));
    CHECK(page->throws("crypto.getRandomValues(new DataView(new ArrayBuffer(1)))").starts_with("TypeMismatchError"));
    CHECK(page->throws("crypto.getRandomValues(new Uint8Array(65537))").starts_with("QuotaExceededError"));
    CHECK(page->throws("crypto.getRandomValues([1])").starts_with("TypeError"));
    CHECK_EQ(page->console, "");
}

bool sent_header(Page const& page, std::string_view header)
{
    return std::find(page.request_headers.begin(), page.request_headers.end(), header) != page.request_headers.end();
}

// An extension's own page reads the sites its manifest gives it as their own
// pages do; and a script reads the rules of a
// linked style sheet that came from its document's origin, and of no other.
void test_granted_sites_and_linked_sheets()
{
    bindings::HostHooks hooks;
    hooks.extension_host_access = [](net::Url const& target) { return target.host == "other.test"; };
    Page page("<!DOCTYPE html><link rel=stylesheet href=/own.css><link rel=stylesheet href=https://third.test/far.css><p>x</p>",
        "https://example.test/dir/page.html", hooks);
    page.load();
    net::FetchResponse plain;
    plain.status = 200;
    plain.status_text = "OK";
    plain.headers.push_back({ "Content-Type", "text/plain" });
    std::string const words = "words";
    plain.body.assign(words.begin(), words.end());
    page.responses["https://other.test/plain"] = plain; // no Access-Control-Allow-Origin
    page.responses["https://third.test/plain"] = plain;
    net::FetchResponse sheet;
    sheet.status = 200;
    sheet.status_text = "OK";
    sheet.headers.push_back({ "Content-Type", "text/css" });
    std::string const rules = "p { color: red } div { margin: 0 }";
    sheet.body.assign(rules.begin(), rules.end());
    page.responses["https://example.test/own.css"] = sheet;
    page.responses["https://third.test/far.css"] = sheet;

    page.eval("var out = []; function tell(name) { return function (r) { return r.text().then(function (t) { out.push(name + ':' + r.status + ':' + r.type + ':' + t); }); }; }"
              "function fail(name) { return function () { out.push(name + ':failed'); }; }"
              "fetch('https://other.test/plain').then(tell('granted'), fail('granted'));"
              "fetch('https://third.test/plain').then(tell('other'), fail('other'));");
    for (int i = 0; i < 6; ++i)
        page.realm->run_pending();
    CHECK_EQ(page.string("out.sort().join('|')"), "granted:200:basic:words|other:failed");

    CHECK_EQ(page.string("document.styleSheets.length + ':' + document.styleSheets[0].cssRules.length + ':' + document.styleSheets[0].cssRules[1].selectorText"),
        "2:2:div");
    CHECK_EQ(page.string("(function () { try { return String(document.styleSheets[1].cssRules.length); } catch (e) { return e.name; } })()"), "SecurityError");
    CHECK_EQ(page.string("(function () { try { document.styleSheets[1].insertRule('p {}', 0); return 'in'; } catch (e) { return e.name; } })()"), "SecurityError");
    CHECK_EQ(page.string("(function () { try { document.styleSheets[1].deleteRule(0); return 'out'; } catch (e) { return e.name; } })()"), "SecurityError");
    // A rule put into the linked sheet and one taken out are the sheet's.
    CHECK_EQ(page.string("document.styleSheets[0].insertRule('span { top: 0 }', 2) + ':' + document.styleSheets[0].cssRules.length"), "2:3");
    CHECK_EQ(page.string("document.styleSheets[0].deleteRule(0), document.styleSheets[0].cssRules[0].selectorText"), "div");
}

void test_fetch_and_xhr()
{
    auto page = loaded("<!DOCTYPE html><form id=f><input name=a value=1><input name=b type=checkbox checked><input name=c type=checkbox>"
                       "<textarea name=t>tt</textarea><input name=d disabled value=no><input type=submit name=go value=Go></form>");
    net::FetchResponse json;
    json.status = 200;
    json.status_text = "OK";
    json.headers.push_back({ "Content-Type", "application/json" });
    json.headers.push_back({ "X-Custom", "yes" });
    json.headers.push_back({ "Set-Cookie", "a=b" });
    std::string const json_body = "{\"a\":1}";
    json.body.assign(json_body.begin(), json_body.end());
    page->responses["https://example.test/api"] = json;
    page->responses["https://example.test/post"] = json;
    page->responses["https://other.test/plain"] = json; // no Access-Control-Allow-Origin
    net::FetchResponse allowed = json;
    allowed.headers.push_back({ "Access-Control-Allow-Origin", "*" });
    allowed.headers.push_back({ "Access-Control-Allow-Methods", "PUT" });
    allowed.headers.push_back({ "Access-Control-Allow-Headers", "x-custom" });
    page->responses["https://other.test/open"] = allowed;
    net::FetchResponse exposed = allowed;
    exposed.headers.push_back({ "Access-Control-Expose-Headers", "X-Custom" });
    page->responses["https://other.test/exposed"] = exposed;
    net::FetchResponse redirect;
    redirect.status = 302;
    redirect.status_text = "Found";
    redirect.headers.push_back({ "Location", "/api" });
    page->responses["https://example.test/r"] = redirect;

    // fetch: a same-origin JSON response, delivered on the next task; the
    // forbidden Set-Cookie never reaches the page.
    page->eval("var out = []; fetch('/api').then(function (r) { out.push(r.status + ':' + r.ok + ':' + r.type + ':' + r.url + ':' + r.headers.get('content-type') + ':' + r.headers.get('x-custom') + ':' + r.headers.get('set-cookie') + ':' + r.bodyUsed); return r.json(); }).then(function (j) { out.push(j.a); });");
    CHECK_EQ(page->number("out.length"), 0);
    page->realm->run_pending();
    CHECK_EQ(page->string("out.join('|')"), "200:true:basic:https://example.test/api:application/json:yes:null:false|1");
    CHECK_EQ(page->requests.back(), "GET https://example.test/api");
    CHECK(sent_header(*page, "Accept: */*"));
    // A POST: the method, the body, its Content-Type and the Origin reach
    // the loader; a forbidden request header does not.
    page->requests.clear();
    page->request_headers.clear();
    page->eval("out = []; fetch('/post', { method: 'post', headers: { 'X-Token': 'abc', cookie: 'no' }, body: 'hello' }).then(function (r) { out.push(r.status); });");
    page->realm->run_pending();
    CHECK_EQ(page->string("out.join()"), "200");
    CHECK_EQ(page->requests.back(), "POST https://example.test/post hello");
    CHECK(sent_header(*page, "x-token: abc"));
    CHECK(sent_header(*page, "content-type: text/plain;charset=UTF-8"));
    CHECK(sent_header(*page, "Origin: https://example.test"));
    CHECK(!sent_header(*page, "cookie: no"));
    // Cross-origin: no allow-origin is a network error; a star is a cors
    // response showing the safelisted headers only, unless exposed.
    page->eval("out = []; fetch('https://other.test/plain').then(function () { out.push('ok'); }, function (e) { out.push(e.name + ':' + e.message); });");
    page->realm->run_pending();
    CHECK_EQ(page->string("out.join()"), "TypeError:Failed to fetch");
    page->eval("out = []; fetch('https://other.test/open').then(function (r) { out.push(r.type + ':' + r.headers.get('content-type') + ':' + r.headers.get('x-custom')); }); fetch('https://other.test/exposed').then(function (r) { out.push(r.headers.get('x-custom')); });");
    page->realm->run_pending();
    CHECK_EQ(page->string("out.join('|')"), "cors:application/json:null|yes");
    page->eval("out = []; fetch('https://other.test/plain', { mode: 'no-cors' }).then(function (r) { out.push(r.type + ':' + r.status + ':' + r.ok + ':' + r.headers.get('content-type') + ':' + r.url); return r.text(); }).then(function (t) { out.push('[' + t + ']'); });");
    page->realm->run_pending();
    CHECK_EQ(page->string("out.join('|')"), "opaque:0:false:null:|[]");
    page->requests.clear();
    page->eval("out = []; fetch('https://other.test/open', { mode: 'same-origin' }).catch(function (e) { out.push(e.name); }); fetch('https://other.test/open', { credentials: 'include' }).catch(function (e) { out.push(e.name); });");
    page->realm->run_pending();
    CHECK_EQ(page->string("out.join()"), "TypeError,TypeError");
    CHECK_EQ(page->requests.size(), 1u); // the same-origin refusal made no request; the credentialed one did and failed the check
    // A preflight goes first for a PUT with a custom header.
    page->requests.clear();
    page->eval("out = []; fetch('https://other.test/open', { method: 'PUT', headers: { 'X-Custom': '1' }, body: 'b' }).then(function (r) { out.push(r.status); });");
    page->realm->run_pending();
    CHECK_EQ(page->string("out.join()"), "200");
    CHECK_EQ(page->requests.size(), 2u);
    if (page->requests.size() == 2) {
        CHECK_EQ(page->requests[0], "OPTIONS https://other.test/open (no credentials)");
        CHECK_EQ(page->requests[1], "PUT https://other.test/open b (no credentials)");
    }
    CHECK(sent_header(*page, "Access-Control-Request-Method: PUT"));
    CHECK(sent_header(*page, "Access-Control-Request-Headers: x-custom"));
    // The redirect modes.
    page->eval("out = []; fetch('/r', { redirect: 'manual' }).then(function (r) { out.push(r.type + ':' + r.status); }); fetch('/r', { redirect: 'error' }).catch(function (e) { out.push(e.name); }); fetch('/r').then(function (r) { out.push(r.status); });");
    page->realm->run_pending();
    CHECK_EQ(page->string("out.join('|')"), "opaqueredirect:0|TypeError|302");

    // Headers.
    CHECK(page->boolean("(function () { var h = new Headers({ 'Content-Type': 'text/plain', 'X-B': '1' }); h.append('x-b', '2'); h.append('Set-Cookie', 'a=1'); h.append('set-cookie', 'b=2'); return h.get('content-type') === 'text/plain' && h.get('X-B') === '1, 2' && h.has('x-b') && !h.has('nope') && h.get('nope') === null && h.getSetCookie().join('|') === 'a=1|b=2' && [...h.keys()].join() === 'content-type,set-cookie,set-cookie,x-b' && [...h].map(function (p) { return p.join('='); }).join('|') === 'content-type=text/plain|set-cookie=a=1|set-cookie=b=2|x-b=1, 2'; })()"));
    CHECK(page->boolean("(function () { var h = new Headers([['a', '1'], ['A', '2']]); h.set('a', '3'); h.delete('zzz'); var seen = []; h.forEach(function (v, k) { seen.push(k + '=' + v); }); return h.get('a') === '3' && seen.join() === 'a=3' && new Headers(h).get('a') === '3' && new Headers().has('a') === false && Object.prototype.toString.call(h) === '[object Headers]'; })()"));
    CHECK(page->throws("new Headers({ 'bad name': '1' })").starts_with("TypeError"));
    CHECK(page->throws("new Headers({ ok: 'bad\\nvalue' })").starts_with("TypeError"));
    CHECK(page->throws("new Headers([['only-one']])").starts_with("TypeError"));
    CHECK(page->boolean("(function () { var r = new Request('/x', { headers: { Cookie: 'a=b', Accept: 'text/plain', 'Proxy-A': '1' } }); return r.headers.get('cookie') === null && r.headers.get('accept') === 'text/plain' && r.headers.get('proxy-a') === null; })()"));
    page->eval("out = []; fetch('/api').then(function (r) { try { r.headers.set('a', 'b'); out.push('set'); } catch (e) { out.push(e.name); } });");
    page->realm->run_pending();
    CHECK_EQ(page->string("out.join()"), "TypeError");

    // Request and Response.
    CHECK(page->boolean("(function () { var r = new Request('/x?q=1#frag', { method: 'post', body: 'b' }); return r.url === 'https://example.test/x?q=1' && r.method === 'POST' && r.mode === 'cors' && r.credentials === 'same-origin' && r.cache === 'default' && r.redirect === 'follow' && r.referrer === 'about:client' && r.headers.get('content-type') === 'text/plain;charset=UTF-8' && r.signal instanceof AbortSignal && !r.signal.aborted && r.bodyUsed === false && r.body instanceof ReadableStream && r.destination === '' && r.keepalive === false; })()"));
    CHECK(page->boolean("(function () { var a = new Request('https://x.test/p', { method: 'PUT', body: 'z', mode: 'same-origin', credentials: 'include', redirect: 'manual' }); var b = new Request(a); var c = a.clone(); return b.url === a.url && b.method === 'PUT' && b.mode === 'same-origin' && b.credentials === 'include' && b.redirect === 'manual' && c.method === 'PUT' && new Request(a, { method: 'DELETE' }).method === 'DELETE'; })()"));
    CHECK(page->throws("new Request('/x', { method: 'get', body: 'x' })").starts_with("TypeError"));
    CHECK(page->throws("new Request('/x', { method: 'TRACE' })").starts_with("TypeError"));
    CHECK(page->throws("new Request('/x', { mode: 'navigate' })").starts_with("TypeError"));
    CHECK(page->throws("new Request('http://user:pw@x.test/')").starts_with("TypeError"));
    CHECK(page->throws("new Request('https://')").starts_with("TypeError"));
    CHECK(page->throws("new Request()").starts_with("TypeError"));
    page->eval("out = []; var res = new Response('hi', { status: 201, statusText: 'Created', headers: { a: 'b' } }); out.push(res.status + ':' + res.ok + ':' + res.statusText + ':' + res.headers.get('a') + ':' + res.type + ':' + res.url + ':' + res.redirected + ':' + res.headers.get('content-type')); res.text().then(function (t) { out.push(t + ':' + res.bodyUsed); return res.text(); }).catch(function (e) { out.push(e.name); });");
    CHECK_EQ(page->string("out.join('|')"), "201:true:Created:b:default::false:text/plain;charset=UTF-8|hi:true|TypeError");
    CHECK(page->throws("new Response('x', { status: 204 })").starts_with("TypeError"));
    CHECK(page->throws("new Response('x', { status: 199 })").starts_with("RangeError"));
    CHECK(page->boolean("Response.error().type === 'error' && Response.error().status === 0 && Response.redirect('/y', 301).status === 301 && Response.redirect('/y').headers.get('location') === 'https://example.test/y' && Response.redirect('/y').status === 302"));
    CHECK(page->throws("Response.redirect('/y', 200)").starts_with("RangeError"));
    page->eval("out = []; var rj = Response.json({ a: [1, 2] }, { status: 202 }); out.push(rj.status + ':' + rj.headers.get('content-type')); rj.json().then(function (j) { out.push(j.a.join()); }); new Response('a=1&b=2', { headers: { 'content-type': 'application/x-www-form-urlencoded' } }).formData().then(function (f) { out.push(f.get('a') + f.get('b')); }); new Response(new Uint8Array([104, 105])).arrayBuffer().then(function (b) { out.push(b.byteLength); }); new Response('blob', { headers: { 'content-type': 'Text/X' } }).blob().then(function (b) { out.push(b.size + b.type); }); new Response('by').bytes().then(function (u) { out.push(u.length + u.constructor.name); }); new Response('{').json().catch(function (e) { out.push(e.name); });");
    CHECK_EQ(page->string("out.join('|')"), "202:application/json|1,2|12|2|4text/x|2Uint8Array|SyntaxError");

    // FormData: by hand and from a form; every body kind through fetch.
    CHECK(page->boolean("(function () { var fd = new FormData(); fd.append('a', '1'); fd.append('a', '2'); fd.append('b', new Blob(['xy'], { type: 'text/plain' }), 'f.txt'); fd.set('c', 3); var f = fd.get('b'); return fd.get('a') === '1' && fd.getAll('a').join() === '1,2' && fd.has('c') && fd.get('c') === '3' && f instanceof File && f.name === 'f.txt' && f.size === 2 && [...fd.keys()].join() === 'a,a,b,c' && (fd.delete('a'), !fd.has('a')) && [...fd].length === 2; })()"));
    CHECK_EQ(page->string("[...new FormData(document.getElementById('f'))].map(function (p) { return p.join('='); }).join('|')"), "a=1|b=on|t=tt");
    CHECK(page->throws("new FormData(document.body)").starts_with("TypeError"));
    page->requests.clear();
    page->request_headers.clear();
    page->eval("var fd2 = new FormData(); fd2.append('k', 'v'); fd2.append('file', new Blob(['zz'], { type: 'text/plain' }), 'z.txt'); fetch('/post', { method: 'POST', body: fd2 }); fetch('/post', { method: 'POST', body: new URLSearchParams('q=a b&r=1') }); fetch('/post', { method: 'POST', body: new Blob(['bl'], { type: 'application/x-bl' }) }); fetch('/post', { method: 'POST', body: new Uint8Array([65, 66]) });");
    page->realm->run_pending();
    CHECK_EQ(page->requests.size(), 4u);
    if (page->requests.size() == 4) {
        CHECK(page->requests[0].find("Content-Disposition: form-data; name=\"k\"\r\n\r\nv\r\n") != std::string::npos);
        CHECK(page->requests[0].find("name=\"file\"; filename=\"z.txt\"\r\nContent-Type: text/plain\r\n\r\nzz\r\n") != std::string::npos);
        CHECK_EQ(page->requests[1], "POST https://example.test/post q=a+b&r=1");
        CHECK_EQ(page->requests[2], "POST https://example.test/post bl");
        CHECK_EQ(page->requests[3], "POST https://example.test/post AB");
    }
    CHECK(std::any_of(page->request_headers.begin(), page->request_headers.end(), [](std::string const& h) { return h.starts_with("content-type: multipart/form-data; boundary=----SashfoldFormBoundary"); }));
    if (!sent_header(*page, "content-type: application/x-www-form-urlencoded;charset=UTF-8")) {
        std::string all;
        for (std::string const& header : page->request_headers)
            all += header + " ; ";
        test::fail("urlencoded content-type not sent; headers were: " + all, __FILE__, __LINE__);
    }
    CHECK(sent_header(*page, "content-type: application/x-bl"));

    // AbortController: the event, the reason, a fetch rejected as it is
    // aborted, an already-aborted signal rejected with no request made.
    page->eval("out = []; var ac = new AbortController(); ac.signal.addEventListener('abort', function (e) { out.push('event:' + e.type + ':' + ac.signal.aborted); }); fetch('/api', { signal: ac.signal }).catch(function (e) { out.push(e.name + ':' + (e === ac.signal.reason)); }); ac.abort();");
    CHECK_EQ(page->string("out.join('|')"), "event:abort:true|AbortError:true");
    page->realm->run_pending();
    CHECK_EQ(page->string("out.join('|')"), "event:abort:true|AbortError:true");
    CHECK(page->boolean("(function () { var s = AbortSignal.abort('why'); var c2 = new AbortController(); c2.abort(); var ok = false; try { s.throwIfAborted(); } catch (e) { ok = e === 'why'; } return s.aborted && s.reason === 'why' && ok && c2.signal.reason.name === 'AbortError' && c2.signal.reason instanceof DOMException && new AbortController().signal.aborted === false; })()"));
    page->requests.clear();
    page->eval("out = []; fetch('/api', { signal: AbortSignal.abort() }).catch(function (e) { out.push(e.name); });");
    CHECK_EQ(page->string("out.join()"), "AbortError");
    CHECK(page->requests.empty());
    page->eval("out = []; var ts = AbortSignal.timeout(50); ts.onabort = function () { out.push(ts.reason.name); };");
    page->clock += 100;
    page->realm->run_pending();
    CHECK_EQ(page->string("out.join()"), "TimeoutError");

    // XMLHttpRequest: the states and events of a GET, the headers combined
    // and the forbidden one dropped, the response headers read back.
    page->requests.clear();
    page->request_headers.clear();
    page->eval("var log = []; var x = new XMLHttpRequest(); x.onreadystatechange = function () { log.push('rs' + x.readyState); }; x.addEventListener('loadstart', function () { log.push('start'); }); x.onprogress = function (e) { log.push('progress:' + e.loaded + '/' + e.total + ':' + e.lengthComputable); }; x.onload = function () { log.push('load:' + x.status + ':' + x.statusText + ':' + x.responseText + ':' + x.getResponseHeader('Content-Type') + ':' + x.getResponseHeader('nope') + ':' + x.responseURL); }; x.onloadend = function () { log.push('end'); }; x.open('GET', '/api'); x.setRequestHeader('X-A', '1'); x.setRequestHeader('x-a', '2'); x.setRequestHeader('Cookie', 'no'); log.push('sent:' + x.readyState); x.send();");
    CHECK_EQ(page->string("log.join('|')"), "rs1|sent:1|start");
    page->realm->run_pending();
    CHECK_EQ(page->string("log.join('|')"), "rs1|sent:1|start|rs2|rs3|progress:7/7:true|rs4|load:200:OK:{\"a\":1}:application/json:null:https://example.test/api|end");
    CHECK_EQ(page->requests.back(), "GET https://example.test/api");
    CHECK(sent_header(*page, "x-a: 1, 2"));
    CHECK(!sent_header(*page, "cookie: no"));
    CHECK(page->boolean("x.getAllResponseHeaders() === 'content-type: application/json\\r\\nx-custom: yes\\r\\n' && x.readyState === 4 && XMLHttpRequest.DONE === 4 && x.DONE === 4 && x.UNSENT === 0 && x.upload instanceof XMLHttpRequestUpload && x instanceof XMLHttpRequestEventTarget && x.responseXML === null"));
    CHECK(page->boolean("(function () { var s = new XMLHttpRequest(); s.open('GET', '/api', false); s.send(); return s.readyState === 4 && s.status === 200 && s.responseText === '{\"a\":1}'; })()"));
    page->eval("log = []; var j = new XMLHttpRequest(); j.open('GET', '/api'); j.responseType = 'json'; j.onload = function () { log.push(j.response.a + ':' + (j.response === j.response)); }; j.send(); var ab = new XMLHttpRequest(); ab.open('GET', '/api'); ab.responseType = 'arraybuffer'; ab.onload = function () { log.push(ab.response.byteLength + ':' + (ab.response instanceof ArrayBuffer)); }; ab.send(); var bl = new XMLHttpRequest(); bl.open('GET', '/api'); bl.responseType = 'blob'; bl.onload = function () { log.push(bl.response.size + ':' + bl.response.type); }; bl.send();");
    page->realm->run_pending();
    CHECK_EQ(page->string("log.join('|')"), "1:true|7:true|7:application/json");
    CHECK(page->throws("(function () { var t = new XMLHttpRequest(); t.open('GET', '/api'); t.responseType = 'json'; return t.responseText; })()").starts_with("InvalidStateError"));
    // A network error and an abort.
    page->eval("log = []; var bad = new XMLHttpRequest(); bad.onerror = function () { log.push('error:' + bad.status + ':' + bad.readyState); }; bad.onloadend = function () { log.push('end'); }; bad.onload = function () { log.push('load'); }; bad.open('GET', '/missing'); bad.send(); var ab2 = new XMLHttpRequest(); ab2.onabort = function () { log.push('abort:' + ab2.readyState); }; ab2.open('GET', '/api'); ab2.send(); ab2.abort(); log.push('after:' + ab2.readyState);");
    CHECK_EQ(page->string("log.join('|')"), "abort:4|after:0");
    page->realm->run_pending();
    CHECK_EQ(page->string("log.join('|')"), "abort:4|after:0|error:0:4|end");
    // Bodies and the method rules; the errors the states impose.
    page->requests.clear();
    page->request_headers.clear();
    page->eval("var p = new XMLHttpRequest(); p.open('POST', '/post'); p.send(new URLSearchParams('a=1&b=2')); var q = new XMLHttpRequest(); q.open('POST', '/post'); q.setRequestHeader('Content-Type', 'text/x'); q.send('body'); var hd = new XMLHttpRequest(); hd.open('HEAD', '/api'); hd.send('ignored'); var fdx = new XMLHttpRequest(); fdx.open('POST', '/post'); var fd3 = new FormData(); fd3.append('m', '1'); fdx.send(fd3);");
    page->realm->run_pending();
    CHECK_EQ(page->requests.size(), 4u);
    if (page->requests.size() == 4) {
        CHECK_EQ(page->requests[0], "POST https://example.test/post a=1&b=2");
        CHECK_EQ(page->requests[1], "POST https://example.test/post body");
        CHECK_EQ(page->requests[2], "HEAD https://example.test/api");
        CHECK(page->requests[3].find("name=\"m\"\r\n\r\n1\r\n") != std::string::npos);
    }
    CHECK(sent_header(*page, "content-type: application/x-www-form-urlencoded;charset=UTF-8"));
    CHECK(sent_header(*page, "content-type: text/x"));
    CHECK(page->throws("(function () { var u = new XMLHttpRequest(); u.setRequestHeader('a', 'b'); })()").starts_with("InvalidStateError"));
    CHECK(page->throws("(function () { var u = new XMLHttpRequest(); u.open('TRACE', '/x'); })()").starts_with("SecurityError"));
    CHECK(page->throws("(function () { var u = new XMLHttpRequest(); u.open('GET', 'https://'); })()").starts_with("SyntaxError"));
    CHECK(page->throws("(function () { var u = new XMLHttpRequest(); u.open('GET', '/x'); u.send(); u.send(); })()").starts_with("InvalidStateError"));
    CHECK(page->throws("(function () { var u = new XMLHttpRequest(); u.open('GET', '/x', false); u.responseType = 'json'; })()").starts_with("InvalidAccessError"));
    page->requests.clear();
    page->eval("var w = new XMLHttpRequest(); w.open('GET', 'https://other.test/open'); w.withCredentials = true; w.send();");
    page->realm->run_pending();
    CHECK_EQ(page->requests.back(), "GET https://other.test/open");

    // MessageChannel and window.postMessage: delivered as tasks, in order.
    page->eval("log = []; var ch = new MessageChannel(); ch.port1.onmessage = function (e) { log.push(e.data + ':' + (e instanceof MessageEvent) + ':' + e.origin + ':' + e.type); }; ch.port2.postMessage('hi'); ch.port2.postMessage({ n: 2 }); log.push('posted'); window.addEventListener('message', function (e) { log.push('win:' + e.data + ':' + e.origin + ':' + (e.source === window)); }); postMessage('x', '*'); window.postMessage('y', 'https://nope.test'); log.push('sync');");
    CHECK_EQ(page->string("log.join('|')"), "posted|sync");
    page->realm->run_pending();
    CHECK_EQ(page->string("log.join('|')"), "posted|sync|hi:true:https://example.test:message|[object Object]:true:https://example.test:message|win:x:https://example.test:true");
    page->eval("log = []; var ch2 = new MessageChannel(); ch2.port1.postMessage('early'); ch2.port2.addEventListener('message', function (e) { log.push(e.data); }); ch2.port2.start(); var ch3 = new MessageChannel(); ch3.port2.onmessage = function () { log.push('never'); }; ch3.port2.close(); ch3.port1.postMessage('lost');");
    page->realm->run_pending();
    CHECK_EQ(page->string("log.join('|')"), "early");
    CHECK(page->boolean("(function () { var pe = new ProgressEvent('progress', { lengthComputable: true, loaded: 5, total: 10 }); var me = new MessageEvent('message', { data: 7, origin: 'o' }); return pe.lengthComputable && pe.loaded === 5 && pe.total === 10 && me.data === 7 && me.origin === 'o' && me.source === null && me.ports.length === 0 && me.lastEventId === ''; })()"));
    CHECK(page->console.find("error:") == std::string::npos);
}

void test_content_security_policy()
{
    // The document's policy as the realm applies it: an inline script
    // without its nonce or hash is refused and the next one runs; a
    // handler attribute needs 'unsafe-hashes'; eval, Function and a
    // timer's string need 'unsafe-eval'; an external script's URL is
    // judged with its nonce; fetch() is connect-src's.
    std::vector<std::string> violations;
    std::string const page_url = "https://example.test/dir/page.html";
    net::ContentSecurityPolicy policy(*net::parse_url(page_url));
    policy.set_reporter([&violations](std::string_view message) { violations.emplace_back(message); });
    policy.add_header("script-src 'self' 'nonce-n1' '" + net::ContentSecurityPolicy::sha256_source("log.push('hashed');")
            + "'; connect-src 'self'",
        false);
    bindings::HostHooks hooks;
    hooks.policy = &policy;
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html><head>
<script>var log = ['refused'];</script>
<script nonce="n1">var log = ['nonced'];</script>
<script>log.push('hashed');</script>
<script nonce="n1">
  try { eval('1'); log.push('eval-ran'); } catch (e) { log.push('eval:' + e.name + ':' + (e.message.indexOf("'unsafe-eval'") >= 0)); }
  try { new Function('return 1'); log.push('function-ran'); } catch (e) { log.push('function:' + e.name); }
  log.push('timer:' + setTimeout('log.push("timer-ran")', 0));
</script>
<script src="ok.js" nonce="zzz"></script>
<script src="https://cdn.test/lib.js"></script>
<script src="https://cdn.test/nonced.js" nonce="n1"></script>
</head><body onload="log.push('handler')"><p id="p" onclick="log.push('click')">x</p>
<script nonce="n1">fetch('https://api.test/x').catch(function () {}); fetch('/api/ok').catch(function () {});</script>
</body>)HTML",
        page_url, hooks);
    page->scripts["https://example.test/dir/ok.js"] = "log.push('ok');";
    page->scripts["https://cdn.test/lib.js"] = "log.push('lib');";
    page->scripts["https://cdn.test/nonced.js"] = "log.push('cdn-nonced');";
    page->load();
    page->realm->run_pending();
    page->eval("document.getElementById('p').dispatchEvent(new Event('click'))");
    CHECK_EQ(page->string("log.join(' ')"), "nonced hashed eval:EvalError:true function:EvalError timer:0 ok cdn-nonced");
    CHECK_EQ(page->fetched.size(), 2u);
    CHECK_EQ(page->fetched[0], "https://example.test/dir/ok.js");
    CHECK_EQ(page->fetched[1], "https://cdn.test/nonced.js");
    CHECK_EQ(page->requests.size(), 1u);
    CHECK_EQ(page->requests[0], "GET https://example.test/api/ok");
    CHECK_EQ(page->realm->stats().scripts_refused, 3); // the inline script, the two handlers
    auto const reported = [&violations](std::string_view part) {
        for (std::string const& line : violations)
            if (line.find(part) != std::string::npos)
                return true;
        return false;
    };
    CHECK(reported("Refused to execute inline script"));
    CHECK(reported("Refused to load the script 'https://cdn.test/lib.js'"));
    CHECK(reported("Refused to evaluate a string as JavaScript"));
    CHECK(reported("Refused to execute inline event handler"));
    CHECK(reported("Refused to connect to 'https://api.test/x'"));
    CHECK(page->console.find("lib.js could not be loaded") != std::string::npos);

    // A <meta> policy in the head takes effect for what follows it, and
    // under 'strict-dynamic' a script a trusted script inserted loads
    // while a parser-inserted one needs its nonce. A report-only header
    // speaks and refuses nothing.
    violations.clear();
    net::ContentSecurityPolicy meta_policy(*net::parse_url(page_url));
    meta_policy.set_reporter([&violations](std::string_view message) { violations.emplace_back(message); });
    meta_policy.add_header("script-src 'none'", true);
    bindings::HostHooks meta_hooks;
    meta_hooks.policy = &meta_policy;
    auto second = std::make_unique<Page>(R"HTML(<!DOCTYPE html><head>
<script>var log = ['before-meta'];</script>
<meta http-equiv="Content-Security-Policy" content="script-src 'nonce-m' 'strict-dynamic'">
<script>log.push('after-meta');</script>
<script nonce="m">log.push('nonced'); var s = document.createElement('script'); s.src = 'https://cdn.test/dyn.js'; document.head.appendChild(s);</script>
<script src="https://cdn.test/parser.js" nonce="m"></script>
<script src="https://cdn.test/parser2.js"></script>
</head><body></body>)HTML",
        page_url, meta_hooks);
    second->scripts["https://cdn.test/dyn.js"] = "log.push('dyn');";
    second->scripts["https://cdn.test/parser.js"] = "log.push('parser');";
    second->scripts["https://cdn.test/parser2.js"] = "log.push('parser2');";
    second->load();
    CHECK_EQ(second->string("log.join(' ')"), "before-meta nonced dyn parser");
    CHECK_EQ(second->fetched.size(), 2u);
    CHECK_EQ(meta_policy.policies().size(), 2u);
    CHECK(reported("[Report Only] Refused to execute inline script"));
    CHECK(reported("Refused to load the script 'https://cdn.test/parser2.js'"));

    // A sandbox without allow-scripts: nothing runs.
    net::ContentSecurityPolicy boxed(*net::parse_url(page_url));
    boxed.add_header("sandbox allow-forms", false);
    bindings::HostHooks boxed_hooks;
    boxed_hooks.policy = &boxed;
    auto third = std::make_unique<Page>(R"HTML(<!DOCTYPE html><script>window.ran = 1;</script><body onload="window.loaded = 1"></body>)HTML",
        page_url, boxed_hooks);
    third->load();
    CHECK_EQ(third->string("typeof ran + ':' + typeof loaded"), "undefined:undefined");
    CHECK_EQ(third->realm->stats().scripts_refused, 2);
    CHECK_EQ(third->realm->stats().scripts_run, 0);
}

void test_local_storage_areas()
{
    // localStorage is the host's area for the origin, shared by every
    // document there and counting each change; sessionStorage stays the
    // document's; another origin is another area; an opaque origin gets
    // none of the host's and keeps its own.
    std::map<std::string, bindings::StorageArea> areas;
    bindings::HostHooks hooks;
    hooks.local_storage = [&areas](std::string const& origin) { return &areas[origin]; };
    auto first = std::make_unique<Page>(
        "<script>localStorage.setItem('a', '1'); localStorage.b = '2'; sessionStorage.setItem('s', 'x');</script>",
        "https://example.test/one.html", hooks);
    first->load();
    CHECK_EQ(areas.size(), 1u);
    CHECK_EQ(areas["https://example.test"].items.size(), 2u);
    CHECK_EQ(areas["https://example.test"].changes, std::uint64_t { 2 });
    auto second = std::make_unique<Page>(
        "<script>document.title = localStorage.length + ':' + localStorage.getItem('a') + ':' + localStorage.b + ':' + localStorage.key(1) + ':' + sessionStorage.length;"
        " localStorage.removeItem('a'); delete localStorage.b; localStorage.c = '3'; localStorage.clear(); localStorage.clear();</script>",
        "https://example.test/two.html", hooks);
    second->load();
    CHECK_EQ(second->string("document.title"), "2:1:2:b:0");
    CHECK_EQ(areas["https://example.test"].items.size(), 0u);
    CHECK_EQ(areas["https://example.test"].changes, std::uint64_t { 6 }); // an empty clear counts nothing
    auto other = std::make_unique<Page>("<script>localStorage.x = 'y';</script>", "https://other.test/", hooks);
    other->load();
    CHECK_EQ(areas.size(), 2u);
    CHECK_EQ(areas["https://other.test"].items.size(), 1u);
    auto opaque = std::make_unique<Page>("<script>localStorage.q = '1'; document.title = localStorage.length;</script>", "data:text/html,x", hooks);
    opaque->load();
    CHECK_EQ(areas.size(), 2u);
    CHECK_EQ(opaque->string("document.title"), "1");
}

// A frame's document with a realm of its own in the page's agent, under the
// same heap stress as every page here.
void test_frames_have_realms_of_their_own()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        answer.url = *net::parse_url("about:srcdoc");
        answer.origin = base;
        answer.srcdoc = true;
        if (policy)
            answer.policy = *policy;
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<iframe id=f srcdoc="<p id=inner>hi</p><script>var childValue = 7; window.timerId = setTimeout(function () { window.ranAs = this === window; }, 5); setTimeout('stringRan = true', 5);</script>"></iframe>
<script>var parentValue = 1;</script>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    CHECK_EQ(page->string("document.getElementById('f').contentDocument.getElementById('inner').textContent"), "hi");
    CHECK(page->boolean("document.getElementById('f').contentWindow !== window"));
    // The frame's script ran in the frame's global, not the page's.
    CHECK(page->boolean("document.getElementById('f').contentWindow.childValue === 7 && typeof childValue === 'undefined'"));
    CHECK(page->boolean("document.getElementById('f').contentWindow.parent === window && document.getElementById('f').contentWindow.top === window"));
    CHECK(page->boolean("document.getElementById('f').contentWindow.frameElement === document.getElementById('f')"));
    CHECK(page->boolean("window.parent === window && window.top === window && window.frameElement === null"));
    // The frame's timers run as the frame, and the page's clearTimeout of the
    // same id leaves them be.
    page->eval("clearTimeout(document.getElementById('f').contentWindow.timerId);");
    page->clock = 2000;
    page->realm->run_pending();
    CHECK(page->boolean("document.getElementById('f').contentWindow.ranAs === true"));
    CHECK(page->boolean("document.getElementById('f').contentWindow.stringRan === true && typeof stringRan === 'undefined'"));
    // A page script writing a frame element's style moves the frame's
    // mutation count, not the page's.
    dom::Node* const frame_node = page->realm->node_of(page->eval("document.getElementById('f')").value);
    bindings::Realm* const frame_realm = frame_node && frame_node->is_element()
        ? page->realm->frame_realm(*static_cast<dom::Element*>(frame_node))
        : nullptr;
    CHECK(frame_realm != nullptr);
    if (frame_realm) {
        std::uint64_t const page_before = page->realm->mutation_count();
        std::uint64_t const frame_before = frame_realm->mutation_count();
        page->eval("document.getElementById('f').contentDocument.getElementById('inner').style.color = 'red';");
        CHECK(frame_realm->mutation_count() > frame_before);
        CHECK_EQ(page->realm->mutation_count(), page_before);
    }
    // A node of the frame's document adopted into the page's.
    CHECK(page->boolean("document.body.appendChild(document.getElementById('f').contentDocument.getElementById('inner')).parentNode === document.body"));
    CHECK_EQ(page->string("document.getElementById('inner').textContent"), "hi");
    // The engine's Streams program, parsed once for the interpreter the page
    // and its frame share and run again in the frame: the frame's classes are
    // its own, made from its own intrinsics, and they work there.
    CHECK(page->boolean("(function () { var w = document.getElementById('f').contentWindow;"
                        " var s = new w.ReadableStream({ start: function (c) { c.enqueue(1); c.close(); } });"
                        " return w.ReadableStream !== ReadableStream && w.TransformStream !== TransformStream && typeof w.WritableStream === 'function'"
                        " && Object.getPrototypeOf(s) === w.ReadableStream.prototype && Object.getPrototypeOf(w.ReadableStream.prototype) === w.Object.prototype"
                        " && s instanceof w.ReadableStream && !(s instanceof ReadableStream) && s.getReader().read() instanceof w.Promise; })()"));
    CHECK_EQ(page->console, "");
}

// A frame's window events are its own: its load and a message it posts to
// itself arrive at the frame's window, with that window as their target and
// source, whatever realm the host is running when it delivers them, and the
// page's own handlers see neither.
void test_a_frames_window_events_are_its_own()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        answer.url = *net::parse_url("about:srcdoc");
        answer.origin = base;
        answer.srcdoc = true;
        if (policy)
            answer.policy = *policy;
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<script>var pageLoads = 0; var pageMessages = 0; onload = function () { pageLoads++; }; addEventListener('message', function () { pageMessages++; });</script>
<iframe id=f srcdoc="<script>onload = function (e) { window.loadSeenOnItself = e.currentTarget === window && this === window; }; addEventListener('message', function (e) { window.messageSeenOnItself = e.source === window && e.currentTarget === window && e.data === 'to itself'; }); postMessage('to itself', '*');</script>"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    page->realm->run_pending();
    CHECK(page->boolean("document.getElementById('f').contentWindow.loadSeenOnItself === true"));
    CHECK(page->boolean("document.getElementById('f').contentWindow.messageSeenOnItself === true"));
    CHECK(page->boolean("pageLoads === 1 && pageMessages === 0"));
    CHECK_EQ(page->console, "");
}

// A frame's realm ends before the heap its wrappers live in, and lets every
// wrapper of its documents go of its node, not only those in the tree: an
// element and a fragment its script made and kept, never inserted, go with
// the frame's document, and the heap's teardown after the page's realm ends
// reads nothing of it.
void test_a_frames_detached_nodes_go_with_it()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        answer.url = *net::parse_url("about:srcdoc");
        answer.origin = base;
        answer.srcdoc = true;
        if (policy)
            answer.policy = *policy;
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<iframe id=f srcdoc="<script>window.kept = document.createElement('div'); kept.id = 'kept'; window.keptFragment = document.createDocumentFragment(); keptFragment.appendChild(document.createElement('span'));</script>"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    CHECK(page->boolean("document.getElementById('f').contentWindow.kept.id === 'kept'"));
    CHECK(page->boolean("document.getElementById('f').contentWindow.keptFragment.firstChild.localName === 'span'"));
    CHECK_EQ(page->console, "");
    page.reset();
}

// Messages between windows: the source and the origin are the sender's, the
// window whose script called postMessage, whichever window's method it called;
// "/" means the sender's origin, as do one argument and options without a
// target origin; a target origin the receiving document does not have
// delivers nothing, and one that does not parse throws.
void test_messages_between_windows()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        answer.url = *net::parse_url("about:srcdoc");
        answer.origin = base;
        answer.srcdoc = true;
        if (policy)
            answer.policy = *policy;
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<script>var fromFrame = []; addEventListener('message', function (e) { fromFrame.push([e.data, e.origin, e.source === document.getElementById('f').contentWindow]); });</script>
<iframe id=f srcdoc="<script>var fromPage = []; addEventListener('message', function (e) { fromPage.push([e.data, e.origin, e.source === parent]); }); parent.postMessage('hello parent', '*');</script>"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    page->eval("var frameWindow = document.getElementById('f').contentWindow;"
               " frameWindow.postMessage('with a slash', '/');"
               " frameWindow.postMessage('one argument');"
               " frameWindow.postMessage('by options', { targetOrigin: 'https://example.test' });"
               " frameWindow.postMessage('lost', 'https://other.test');"
               " var malformed = (function () { try { frameWindow.postMessage('x', 'not a url'); } catch (e) { return e.name === 'SyntaxError' && e.constructor.name === 'DOMException'; } return false; })();");
    page->realm->run_pending();
    CHECK_EQ(page->string("JSON.stringify(fromFrame)"), R"([["hello parent","https://example.test",true]])");
    CHECK_EQ(page->string("JSON.stringify(frameWindow.fromPage)"),
        R"([["with a slash","https://example.test",true],["one argument","https://example.test",true],["by options","https://example.test",true]])");
    CHECK(page->boolean("malformed"));
    CHECK_EQ(page->console, "");
}

// A frame's document follows its iframe. A changed srcdoc or src reopens the
// frame after the script that changed it, with a new window and one load
// event; a removed iframe's frame closes at once — contentWindow null, its
// timers and its own frames' timers never run — and its realm ends once the
// host's entry has returned, so a script still holding its window, a node of
// its document or a token list of one reads nothing rather than freed
// memory, while a node adopted into the page before the removal lives on
// there; a frame can remove its own iframe from inside its own load; and a
// script-inserted iframe opens after the script, with a load event.
void test_a_frames_document_follows_its_iframe()
{
    std::map<std::string, std::string> documents; // by URL, for a src
    documents["https://example.test/dir/second.html"] = "<script>var which = 'second';</script>";
    bindings::HostHooks hooks;
    hooks.frame_document = [&documents](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const& ancestors, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        bindings::FrameDocument answer;
        answer.content_type = "text/html";
        if (policy)
            answer.policy = *policy;
        if (dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc")) {
            answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
            answer.url = *net::parse_url("about:srcdoc");
            // An srcdoc document has its parent's origin, a nested one's too.
            answer.origin = ancestors.empty() ? base : ancestors.back().origin;
            answer.srcdoc = true;
            return answer;
        }
        dom::Attr const* const src = iframe.find_attribute("src");
        std::optional<net::Url> const url = src ? net::parse_url(src->value, &base) : std::nullopt;
        if (!url)
            return std::nullopt;
        auto const it = documents.find(url->serialize());
        if (it == documents.end())
            return std::nullopt;
        answer.bytes.assign(it->second.begin(), it->second.end());
        answer.url = *url;
        answer.origin = *url;
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<script>var loads = {}; document.addEventListener('load', function (e) { if (e.target.tagName === 'IFRAME') loads[e.target.id] = (loads[e.target.id] || 0) + 1; }, true);</script>
<iframe id=a srcdoc="<script>var which = 'first'; setTimeout(function () { parent.aTimerRan = true; }, 5);</script>"></iframe>
<iframe id=b srcdoc="<script>var which = 'b';</script>"></iframe>
<iframe id=c srcdoc="<p id=keep class=x>kept</p><script>var which = 'c'; setTimeout(function () { parent.cTimerRan = true; }, 1500);</script>"></iframe>
<iframe id=d srcdoc="<script>parent.dOpened = (parent.dOpened || 0) + 1; frameElement.remove();</script>"></iframe>
<iframe id=f srcdoc="<iframe id=inner srcdoc='<script>setTimeout(function () { top.innerTimerRan = true; }, 1500);</script>'></iframe>"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    CHECK(page->boolean("loads.a === 1 && loads.b === 1 && loads.c === 1 && loads.f === 1"));
    // d removed its own iframe from inside its load: opened once, no load
    // event at an iframe no longer in the tree.
    CHECK(page->boolean("dOpened === 1 && loads.d === undefined && document.getElementById('d') === null"));

    // A changed srcdoc: the frame's WindowProxy stands for the old window until
    // the task, then for the new one; what a script kept of the old window's
    // own functions stays the old window's.
    page->eval("var a = document.getElementById('a'); var oldWindow = a.contentWindow; var oldSetTimeout = oldWindow.setTimeout;"
               " var oldPostMessage = oldWindow.postMessage; var oldDocumentGetter = Object.getOwnPropertyDescriptor(oldWindow, 'document').get;"
               " a.srcdoc = \"<script>var which = 'changed';</script>\";");
    CHECK(page->boolean("a.contentWindow === oldWindow && oldWindow.which === 'first' && loads.a === 1"));
    // A src in place of a srcdoc: two changes, one navigation.
    page->eval("var b = document.getElementById('b'); b.removeAttribute('srcdoc'); b.src = 'second.html';");
    page->clock = 2000;
    page->realm->run_pending();
    CHECK(page->boolean("a.contentWindow === oldWindow && oldWindow.which === 'changed' && loads.a === 2"));
    CHECK(page->boolean("b.contentWindow.which === 'second' && loads.b === 2"));
    // The old document's timer never ran; the old window's functions answer
    // from nothing.
    CHECK(page->boolean("typeof aTimerRan === 'undefined'"));
    CHECK(page->boolean("oldDocumentGetter.call(undefined).body === null && oldWindow.nosuch === undefined"));
    CHECK(page->boolean("oldPostMessage('x', '*') === undefined && typeof oldSetTimeout(function () { parent.neverRuns = true; }, 0) === 'number'"));

    // A removed iframe: the frame closes at once, and its realm ends when the
    // script that removed it has returned.
    page->eval("var c = document.getElementById('c'); var cWindow = c.contentWindow; var cDoc = c.contentDocument;"
               " var keep = cDoc.getElementById('keep'); var keepStyle = keep.style; var cList = cDoc.body.classList;"
               " document.body.appendChild(keep); c.remove();"
               " var closedAtOnce = c.contentWindow === null && c.contentDocument === null;");
    CHECK(page->boolean("closedAtOnce"));
    CHECK(page->boolean("keep.textContent === 'kept' && keep.parentNode === document.body && keep.ownerDocument === document && keep.className === 'x'"));
    // The adopted node's wrapper is the page's now: writing through it moves
    // the page's mutation count.
    std::uint64_t const before = page->realm->mutation_count();
    page->eval("keepStyle.color = 'red';");
    CHECK(page->realm->mutation_count() > before);
    CHECK_EQ(page->string("keep.getAttribute('style')"), "color: red;");
    CHECK(page->boolean("cWindow.which === 'c' && cWindow.document.body === null && cWindow.keep === undefined"));
    // The TypeError is the frame realm's own, so it is told by name.
    CHECK(page->boolean("cList.length === 0 && (function () { try { cDoc.getElementById('keep'); } catch (e) { return e.name === 'TypeError'; } return false; })()"));
    // Its timer, and a nested frame's, due between the pumps, never run.
    page->eval("document.getElementById('f').remove();");
    page->clock = 3000;
    page->realm->run_pending();
    CHECK(page->boolean("typeof cTimerRan === 'undefined' && typeof innerTimerRan === 'undefined' && typeof neverRuns === 'undefined'"));

    // A script-inserted iframe has its initial about:blank document at once,
    // with no load, and opens what its srcdoc names after the script, once,
    // with a load, behind the same WindowProxy.
    page->eval("var e = document.createElement('iframe'); e.id = 'e';"
               " e.srcdoc = \"<script>parent.eOpened = (parent.eOpened || 0) + 1;</script>\"; document.body.appendChild(e);"
               " var eAtOnce = e.contentWindow;"
               " var blankAtOnce = eAtOnce !== null && e.contentDocument.URL === 'about:blank' && loads.e === undefined && typeof eOpened === 'undefined';");
    page->realm->run_pending();
    CHECK(page->boolean("blankAtOnce && eOpened === 1 && loads.e === 1 && e.contentWindow === eAtOnce"));
    // Removed from inside, by its own script, at the page's ask.
    page->eval("e.contentWindow.eval('frameElement.remove()');");
    CHECK(page->boolean("document.getElementById('e') === null && eOpened === 1"));
    CHECK_EQ(page->console, "");
    page.reset();
}

// An iframe with nothing to show — no src, an empty one, about:blank — has
// the initial about:blank document (HTML §7.5.2): empty, of its parent's
// origin, with a window of its own the moment the iframe is in the tree, so
// a script that makes an iframe for a fresh realm has one before the next
// line runs; its load fires once, after the script. Pointing it somewhere
// later navigates it as any frame; removing it closes it.
void test_an_iframe_has_the_initial_about_blank_document()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const& ancestors, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt; // nothing the host can show: about:blank is the realm's own
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        answer.url = *net::parse_url("about:srcdoc");
        answer.origin = ancestors.empty() ? base : ancestors.back().origin;
        answer.srcdoc = true;
        if (policy)
            answer.policy = *policy;
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<script>var loads = {}; document.addEventListener('load', function (e) { if (e.target.tagName === 'IFRAME') loads[e.target.id] = (loads[e.target.id] || 0) + 1; }, true);</script>
<iframe id=parsed></iframe><iframe id=blank src="about:blank"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    // The parse's own: a window each, empty, the page's origin, one load each.
    CHECK(page->boolean("loads.parsed === 1 && loads.blank === 1"));
    CHECK(page->boolean("parsed.contentWindow !== null && parsed.contentWindow.parent === window && parsed.contentDocument.URL === 'about:blank'"));
    CHECK(page->boolean("parsed.contentDocument.body !== null && parsed.contentDocument.body.childNodes.length === 0 && parsed.contentWindow.origin === 'https://example.test'"));
    CHECK(page->boolean("blank.contentWindow !== null && blank.contentWindow !== parsed.contentWindow"));
    // A script-made iframe: a window the moment it is in the tree, and a
    // realm of its own — its Array is not the page's.
    page->eval("var made = document.createElement('iframe'); made.id = 'made'; var beforeInsert = made.contentWindow;"
               " document.body.appendChild(made); var atOnce = made.contentWindow;"
               " var ownRealm = atOnce !== null && atOnce.Array !== Array && new atOnce.Array() instanceof atOnce.Array;"
               " atOnce.document.body.innerHTML = '<p>written</p>';");
    CHECK(page->boolean("beforeInsert === null && atOnce !== null && ownRealm"));
    // Its load fired inside the insertion: the document's capturing listener
    // saw it, and one added afterwards never will.
    CHECK(page->boolean("made.contentDocument.body.firstChild.textContent === 'written' && loads.made === 1"));
    page->eval("var lateLoad = false; made.addEventListener('load', function () { lateLoad = true; });");
    page->realm->run_pending();
    CHECK(page->boolean("loads.made === 1 && !lateLoad && made.contentWindow === atOnce"));
    // A document a script made has no browsing context, so an iframe put into
    // it gets no navigable and no window (HTML §4.8.5: only an iframe
    // connected to a document with a browsing context creates one).
    CHECK(page->boolean("(function () { var pd = new DOMParser().parseFromString('<body></body>', 'text/html'); var o = pd.createElement('iframe');"
                        " pd.body.appendChild(o); return o.contentWindow === null && o.contentDocument === null; })()"));
    // Pointed at an srcdoc afterwards: navigated, one more load, and the same
    // window, since the srcdoc document has the page's origin as the initial
    // about:blank document it replaces does.
    page->eval("var blankArray = atOnce.Array; made.srcdoc = '<script>var which = \"srcdoc\";</script>';");
    page->realm->run_pending();
    CHECK(page->boolean("made.contentWindow === atOnce && made.contentWindow.which === 'srcdoc' && atOnce.Array === blankArray && loads.made === 2"));
    // Removed: closed at once.
    page->eval("made.remove();");
    CHECK(page->boolean("made.contentWindow === null && atOnce.closed"));
    CHECK_EQ(page->console, "");
    page.reset();
}

// A native of an interface works on the object it is called on — WebIDL's
// relevant realm of `this` — whichever realm's copy of the function was
// called. A page that takes its natives from a frame of its own, the usual
// way to have ones no other script has patched, still changes its own
// history, reads its own document's address and cookies, makes elements of
// its own document and defines elements in its own registry.
void test_a_native_of_another_realm_acts_on_its_receiver()
{
    auto page = std::make_unique<Page>("<!DOCTYPE html><body><div id=d></div><iframe id=f></iframe>", "https://example.test/dir/page.html");
    page->load();
    page->eval("var W = document.getElementById('f').contentWindow;"
               "function said(f) { try { return String(f()); } catch (e) { return 'threw ' + e.name + ': ' + e.message; } }"
               "function getter(proto, name) { return Object.getOwnPropertyDescriptor(proto, name).get; }");
    CHECK(page->boolean("W.History !== History && W.History.prototype.pushState !== History.prototype.pushState"));
    // The page's history, through the frame's History.prototype.
    CHECK_EQ(page->string("said(function () { W.History.prototype.replaceState.call(history, { a: 1 }, '', '/dir/page.html?x=1'); return location.search + ' ' + history.state.a; })"), "?x=1 1");
    CHECK_EQ(page->string("said(function () { var before = history.length; W.History.prototype.pushState.call(history, { b: 2 }, '', '?y=2'); return location.search + ' ' + (history.length - before) + ' ' + history.state.b; })"), "?y=2 1 2");
    CHECK_EQ(page->string("said(function () { return JSON.stringify(getter(W.History.prototype, 'state').call(history)) + ' ' + JSON.stringify(W.history.state); })"), "{\"b\":2} null");
    // The frame's own history is its own still.
    CHECK_EQ(page->string("said(function () { W.history.replaceState({ c: 3 }, ''); return W.history.state.c + ' ' + history.state.b + ' ' + W.location.href; })"), "3 2 about:blank");
    // The page's document, through the frame's Document.prototype.
    CHECK_EQ(page->string("said(function () { return getter(W.Document.prototype, 'URL').call(document); })"), "https://example.test/dir/page.html?y=2");
    CHECK_EQ(page->string("said(function () { var e = W.Document.prototype.createElement.call(document, 'div'); return (e instanceof HTMLDivElement) + ' ' + (e instanceof W.HTMLDivElement) + ' ' + (e.ownerDocument === document); })"), "true false true");
    CHECK_EQ(page->string("said(function () { document.cookie = 'a=1'; return getter(W.Document.prototype, 'cookie').call(document); })"), "a=1");
    CHECK_EQ(page->string("said(function () { var all = W.Document.prototype.querySelectorAll.call(document, 'div'); return (all instanceof NodeList) + ' ' + all.length; })"), "true 1");
    // Its registry of custom elements.
    CHECK_EQ(page->string("said(function () { W.CustomElementRegistry.prototype.define.call(customElements, 'x-mine', class extends HTMLElement {}); return (customElements.get('x-mine') !== undefined) + ' ' + (W.customElements.get('x-mine') !== undefined); })"), "true false");
    // An observer made with the frame's MutationObserver hears of the page's
    // nodes: observers are the agent's, not a realm's (DOM §4.3).
    page->eval("var heard = []; var watcher = new W.MutationObserver(function (records) { heard.push(records.length + ' ' + records[0].type + ' ' + (records[0].target === document.body)); });"
               "watcher.observe(document.body, { childList: true }); document.body.appendChild(document.createElement('i'));");
    CHECK_EQ(page->string("heard.join('|')"), "1 childList true");
    page->eval("watcher.disconnect(); document.body.appendChild(document.createElement('b'));");
    CHECK_EQ(page->string("heard.join('|')"), "1 childList true");
    // An object of the language is nobody's: the frame's Array method makes
    // a frame's array of the page's one.
    CHECK(page->boolean("W.Array.prototype.slice.call([1, 2]) instanceof W.Array"));
    // And a native called on an object of its own realm is as it was.
    CHECK_EQ(page->string("said(function () { var e = W.document.createElement('p'); return (e instanceof W.HTMLParagraphElement) + ' ' + (e instanceof HTMLParagraphElement); })"), "true false");
    CHECK_EQ(page->console, "");
    page.reset();
}

// A window is reached through its WindowProxy (HTML §7.2.3): `window`,
// `globalThis`, `this`, a frame's contentWindow, frames by index, parent and
// top are one object, which follows its frame to the next document and is
// closed with it. A window of another origin shows a script its frames and
// its CrossOriginProperties alone, through functions made for the realm that
// asks, and throws a SecurityError for the rest; its Location does the same.
// The window's own members check `this`.
void test_a_window_of_another_origin_shows_little()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const& ancestors, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        bindings::FrameDocument answer;
        answer.content_type = "text/html";
        dom::Attr const* const src = iframe.find_attribute("src");
        if (dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc")) {
            answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
            answer.url = *net::parse_url("about:srcdoc");
            answer.origin = ancestors.empty() ? base : ancestors.back().origin;
            answer.srcdoc = true;
            if (policy)
                answer.policy = *policy;
        } else if (src && src->value == "https://other.test/frame.html") {
            std::string const html = "<iframe></iframe><iframe name=donotleakme></iframe><script>var secret = 2; window.then = 'x';"
                                     " try { parent.document; parent.postMessage('read', '*'); } catch (e) { parent.postMessage(e.name, '*'); }</script>";
            answer.bytes.assign(html.begin(), html.end());
            answer.url = *net::parse_url(src->value);
            answer.origin = answer.url;
        } else {
            return std::nullopt;
        }
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<script>var messages = []; addEventListener('message', function (e) { messages.push(e.data + ':' + (e.source === frames[1]) + ':' + e.origin); });
function threw(f, name) { try { f(); } catch (e) { return e.name === name; } return false; }</script>
<iframe id=same srcdoc="<iframe name=inner></iframe><script>window.frames = 'override'; var secret = 1;</script>"></iframe>
<iframe id=other src="https://other.test/frame.html"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    page->realm->run_pending();
    // One object for the window, however it is reached.
    CHECK(page->boolean("window === self && window === globalThis"));
    CHECK(page->boolean("this === window"));
    CHECK(page->boolean("(function () { return this; })() === window"));
    CHECK(page->boolean("document.defaultView === window"));
    // Window as WebIDL makes a [Global] interface: its members the window's
    // own, EventTarget's inherited, the chain through Window.prototype.
    CHECK(page->boolean("window instanceof Window && window.constructor === Window && !window.hasOwnProperty('constructor')"));
    CHECK(page->boolean("Object.getPrototypeOf(Object.getPrototypeOf(Object.getPrototypeOf(window))) === EventTarget.prototype"));
    CHECK(page->boolean("Object.getOwnPropertyDescriptor(window, 'addEventListener') === undefined && window.addEventListener === EventTarget.prototype.addEventListener"));
    CHECK(page->boolean("var d = Object.getOwnPropertyDescriptor(window, 'document'); d.enumerable && !d.configurable && d.set === undefined"));
    CHECK(page->boolean("var t = Object.getOwnPropertyDescriptor(window, 'setTimeout'); t.writable && t.enumerable && t.configurable"));
    CHECK(page->boolean("var h = Object.getOwnPropertyDescriptor(window, 'history'); typeof h.get === 'function' && h.set === undefined && h.enumerable"));
    CHECK(page->boolean("screenX = 5; Object.getOwnPropertyDescriptor(window, 'screenX').value === 5 && typeof Object.getOwnPropertyDescriptor(window, 'innerWidth').set === 'function'"));
    CHECK(page->boolean("window.length === 2 && frames[0] === document.getElementById('same').contentWindow && window[1] === document.getElementById('other').contentWindow"));
    page->eval("var s = document.getElementById('same').contentWindow; var w = document.getElementById('other').contentWindow;");
    CHECK(page->boolean("s.parent === window && s.top === window && s.self === s && s.window === s"));
    // The same origin: all of it, the frame's own replacements included.
    CHECK(page->boolean("s.frames === 'override' && s.secret === 1 && s.length === 1 && s.inner === s[0] && s.document.defaultView === s && Object.getPrototypeOf(s) !== null"));
    // Another origin: its frames and its CrossOriginProperties, nothing more.
    CHECK(page->boolean("w.parent === window && w.top === window && w.self === w && w.frames === w && w.window === w && w.closed === false"));
    CHECK(page->boolean("w.length === 2 && typeof w[0] === 'object' && w.donotleakme === w[1] && w.then === undefined"));
    CHECK(page->boolean("threw(function () { return w['']; }, 'SecurityError')"));
    CHECK(page->boolean("document.getElementById('other').contentDocument === null"));
    CHECK(page->boolean("threw(function () { return w.secret; }, 'SecurityError') && threw(function () { return w.document; }, 'SecurityError')"));
    CHECK(page->boolean("threw(function () { w.secret = 1; }, 'SecurityError') && threw(function () { delete w.parent; }, 'SecurityError')"));
    CHECK(page->boolean("threw(function () { Object.defineProperty(w, 'x', { value: 1 }); }, 'SecurityError') && threw(function () { return 'secret' in w; }, 'SecurityError')"));
    CHECK(page->boolean("threw(function () { return Object.getOwnPropertyDescriptor(w, '2'); }, 'SecurityError')"));
    CHECK(page->boolean("Object.getPrototypeOf(w) === null && Object.isExtensible(w) && Reflect.preventExtensions(w) === false"));
    CHECK(page->boolean("Reflect.setPrototypeOf(w, null) === true && Reflect.setPrototypeOf(w, {}) === false"));
    CHECK_EQ(page->string("Object.getOwnPropertyNames(w).join()"), "0,1,window,self,location,close,closed,focus,blur,frames,length,top,opener,parent,postMessage,then");
    CHECK_EQ(page->string("Reflect.ownKeys(w).length + ':' + Object.keys(w).join()"), "19:0,1");
    // The functions another origin is shown are the asking realm's, the same
    // each time, and act on the window they were made for.
    CHECK(page->boolean("typeof w.close === 'function' && w.close === w.close && w.close !== close && Object.getPrototypeOf(w.close) === Function.prototype"));
    CHECK(page->boolean("var parentGetter = Object.getOwnPropertyDescriptor(w, 'parent').get; parentGetter.call(undefined) === window && parentGetter.name === 'get parent'"));
    CHECK(page->boolean("({}).toString.call(w) === '[object Object]'"));
    // Its Location: the href setter and replace.
    CHECK(page->boolean("w.location === w.location && typeof w.location.replace === 'function' && Object.getOwnPropertyDescriptor(w.location, 'href').get === undefined"));
    CHECK(page->boolean("threw(function () { return w.location.href; }, 'SecurityError') && threw(function () { return w.location.pathname; }, 'SecurityError')"));
    CHECK(page->boolean("Object.getPrototypeOf(w.location) === null && Object.getOwnPropertyNames(w.location).join() === 'href,replace,then'"));
    CHECK(page->boolean("s.location.href === 'about:srcdoc' && Object.getPrototypeOf(s.location) === s.Location.prototype"));
    // What the functions another origin is shown throw before they reach the
    // window is the asking realm's: a `this` that is no location, a URL that
    // is no string.
    CHECK(page->boolean("var hrefSetter = Object.getOwnPropertyDescriptor(w.location, 'href').set;"
                        " (function () { try { hrefSetter.call({}, 'x'); } catch (e) { return e instanceof TypeError; } return false; })()"));
    CHECK(page->boolean("(function () { try { w.location.href = Symbol(); } catch (e) { return e instanceof TypeError; } return false; })()"
                        " && (function () { try { w.location = Symbol(); } catch (e) { return e instanceof TypeError; } return false; })()"));
    // window.location's setter forwards to the Location's href setter, as a
    // [[Set]] from the setter's own realm ([PutForwards=href], WebIDL §3.7.6):
    // a URL that is no string throws from that href setter, the frame's own
    // for a frame of the same origin, the asking realm's for another origin.
    CHECK(page->boolean("var locationSetter = Object.getOwnPropertyDescriptor(window, 'location').set;"
                        " (function () { try { locationSetter.call(s, Symbol()); } catch (e) { return e instanceof s.TypeError && !(e instanceof TypeError); } return false; })()"));
    CHECK(page->boolean("(function () { try { locationSetter.call(w, Symbol()); } catch (e) { return e instanceof TypeError; } return false; })()"));
    // Only the setter forwards; the getter takes no argument, so it converts
    // none and a symbol passed to it is ignored.
    CHECK(page->boolean("Object.getOwnPropertyDescriptor(window, 'location').get.call(window, Symbol()) === location"));
    // The window's bars, window.external and the media event handlers.
    CHECK(page->boolean("locationbar.visible === true && toolbar instanceof BarProp && typeof external.AddSearchProvider === 'function' && 'oncanplay' in window && onended === null"));
    // The window's own members check `this`: another origin's window only for
    // what that origin shows, and anything else is no window at all.
    CHECK(page->boolean("var documentGetter = Object.getOwnPropertyDescriptor(window, 'document').get; threw(function () { documentGetter.call(w); }, 'SecurityError') && documentGetter.call(s) === s.document"));
    CHECK(page->boolean("Object.getOwnPropertyDescriptor(window, 'closed').get.call(w) === false && threw(function () { documentGetter.call({}); }, 'TypeError')"));
    CHECK(page->boolean("var hrefGetter = Object.getOwnPropertyDescriptor(location, 'href').get; threw(function () { hrefGetter.call(w.location); }, 'SecurityError') && hrefGetter.call(s.location) === 'about:srcdoc'"));
    // What the frame of another origin met reaching into the page; the
    // message's source is that frame's WindowProxy.
    CHECK_EQ(page->string("messages.join()"), "SecurityError:true:https://other.test");
    // Events and timers see the WindowProxy.
    page->eval("addEventListener('custom', function (e) { window.eventSaw = e.target === window && e.currentTarget === window && this === window; }); dispatchEvent(new Event('custom'));"
               " setTimeout(function () { window.timerSaw = this === window; }, 0);");
    page->clock += 10;
    page->realm->run_pending();
    CHECK(page->boolean("eventSaw === true && timerSaw === true"));
    // A frame going on to another document keeps its WindowProxy; removed, its
    // window is closed and has no parent or top.
    page->eval("var held = s; var oldArray = s.Array; document.getElementById('same').srcdoc = '<script>var second = 2;</script>';");
    page->realm->run_pending();
    CHECK(page->boolean("held === document.getElementById('same').contentWindow && held.second === 2 && held.secret === undefined && held.Array !== oldArray && held.length === 0"));
    page->eval("document.getElementById('same').remove();");
    CHECK(page->boolean("held.closed === true && held.parent === null && held.top === null && window.length === 1 && frames[0] === w"));
    CHECK_EQ(page->console, "");
    page.reset();
}

// document.domain (HTML §7.1.3): a document may set its domain to its own
// host, or to a suffix of it that is not a public suffix, and from then on it
// is same origin-domain only with documents that set the same: a frame of the
// page's own origin that sets it is another origin to the page until the page
// sets it too. An srcdoc or about:blank document has the page's origin itself,
// so what either sets is both's. A document with no window may not set it.
void test_document_domain_relaxes_the_same_origin_rule()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const& ancestors, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        bindings::FrameDocument answer;
        answer.content_type = "text/html";
        dom::Attr const* const src = iframe.find_attribute("src");
        if (dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc")) {
            answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
            answer.url = *net::parse_url("about:srcdoc");
            answer.origin = ancestors.empty() ? base : ancestors.back().origin;
            answer.srcdoc = true;
            if (policy)
                answer.policy = *policy;
        } else if (src && src->value == "https://www.example.test/frame.html") {
            std::string const html = "<script>var secret = 1; document.domain = document.domain;</script>";
            answer.bytes.assign(html.begin(), html.end());
            answer.url = *net::parse_url(src->value);
            answer.origin = answer.url;
        } else {
            return std::nullopt;
        }
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<script>function threw(f, name) { try { f(); } catch (e) { return e.name === name; } return false; }</script>
<iframe id=f src="https://www.example.test/frame.html"></iframe>
<iframe id=g srcdoc="<script>var shared = 3;</script>"></iframe>)HTML",
        "https://www.example.test/page.html", std::move(hooks));
    page->load();
    page->eval("var f = document.getElementById('f').contentWindow; var g = document.getElementById('g').contentWindow;"
               " var blank = document.createElement('iframe'); document.body.appendChild(blank); blank.contentDocument.body.textContent = 'blank';");
    CHECK(page->boolean("document.domain === 'www.example.test'"));
    // The frame at a URL of the page's origin set its domain: another origin
    // to the page now.
    CHECK(page->boolean("threw(function () { return f.secret; }, 'SecurityError') && document.getElementById('f').contentDocument === null"));
    CHECK(page->boolean("threw(function () { document.domain = 'other.test'; }, 'SecurityError') && threw(function () { document.domain = 'test'; }, 'SecurityError')"));
    CHECK(page->boolean("threw(function () { document.domain = 'sub.www.example.test'; }, 'SecurityError')"));
    CHECK(page->boolean("threw(function () { document.implementation.createHTMLDocument('').domain = 'www.example.test'; }, 'SecurityError')"));
    page->eval("document.domain = 'www.example.test';");
    CHECK(page->boolean("f.secret === 1 && document.getElementById('f').contentDocument !== null"));
    // The srcdoc and about:blank frames were given the page's domain with it.
    CHECK(page->boolean("g.shared === 3 && g.document.domain === 'www.example.test' && blank.contentDocument.body.textContent === 'blank'"));
    page->eval("document.domain = 'example.test';");
    CHECK(page->boolean("document.domain === 'example.test' && threw(function () { return f.secret; }, 'SecurityError')"));
    CHECK(page->boolean("g.shared === 3 && g.document.domain === 'example.test' && blank.contentWindow.document.domain === 'example.test'"));
    CHECK_EQ(page->console, "");
    page.reset();
}

// A page of an opaque origin (a file:, a data: URL's) shares it with the
// frames that inherit it: an about:blank, an srcdoc, a Blob of its own, a
// javascript: URL's result. Every other document of an opaque origin has one
// of its own, though each serializes as "null": a fetched file, a data: URL's,
// a sandboxed one, one that failed to load.
void test_frames_inherit_an_opaque_origin()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const& ancestors, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        bindings::FrameDocument answer;
        answer.content_type = "text/html";
        if (dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc")) {
            answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
            answer.url = *net::parse_url("about:srcdoc");
            answer.origin = ancestors.empty() ? base : ancestors.back().origin;
            answer.srcdoc = true;
        } else {
            dom::Attr const* const src = iframe.find_attribute("src");
            std::optional<net::Url> const url = src ? net::parse_url(src->value, &base) : std::nullopt;
            if (!url || src->value.ends_with("missing.html"))
                return std::nullopt;
            // What a fetched frame does: it keeps a secret, tries every way
            // to its neighbors, and says what it reached.
            std::string const text = "<script>var secret = 'kept'; function tries(f) { try { return String(f()); } catch (e) { return e.name; } }"
                                     // (Asked before either has been told apart from anything else.)
                                     "var failed = tries(function () { return parent.frames[5].document; });"
                                     "var inner = document.createElement('iframe'); document.documentElement.append(inner);"
                                     "parent.postMessage([tries(function () { return parent.secret; }), tries(function () { return parent.frames[0].secret; }),"
                                     " tries(function () { return frameElement; }), tries(function () { return inner.contentWindow.frameElement === inner; }), failed].join(), '*');</script>";
            answer.bytes.assign(text.begin(), text.end());
            answer.url = *url;
            answer.origin = *url;
        }
        if (policy)
            answer.policy = *policy;
        return answer;
    };
    for (std::string const address : { "file:///dir/page.html", "data:text/html,page" }) {
        auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<script>var secret = 'the page'; var said = [], own = []; addEventListener('message', function (e) { (String(e.data).startsWith('own') ? own : said).push(e.data); });
function tries(f) { try { return String(f()); } catch (e) { return e.name; } }
function reached(id) { var frame = document.getElementById(id); return [tries(function () { return frame.contentWindow.secret; }), tries(function () { return frame.contentDocument !== null; })].join(); }</script>
<iframe id=srcdoc srcdoc="<script>var secret = 'srcdoc'; parent.postMessage('own ' + (frameElement === parent.document.getElementById('srcdoc')) + ' ' + parent.secret, '/');</script><iframe srcdoc='<script>var secret = &quot;nested&quot;; top.nested = parent.secret + top.secret;</script>'></iframe>"></iframe>
<iframe id=blank></iframe>
<iframe id=url src="javascript:'<script>var secret = 1 + parent.secret;<' + '/script>'"></iframe>
<iframe id=allowed sandbox="allow-scripts allow-same-origin" srcdoc="<script>var secret = 'allowed';</script>"></iframe>
<iframe id=sandboxed sandbox="allow-scripts" srcdoc="<script>var secret = 'sandboxed'; parent.postMessage('own sandboxed', '/');</script>"></iframe>
<iframe id=failed src="file:///dir/missing.html"></iframe>
<iframe id=data src="data:text/html,frame"></iframe>
<iframe id=file src="file:///dir/other.html"></iframe>)HTML",
            address, hooks);
        page->load();
        page->realm->run_pending();
        CHECK_EQ(page->string("reached('srcdoc')"), "srcdoc,true");
        CHECK_EQ(page->string("document.getElementById('srcdoc').contentWindow.frames[0].secret + ' ' + nested"), "nested srcdocthe page");
        CHECK_EQ(page->string("document.getElementById('blank').contentWindow.secret = 'blank'; reached('blank')"), "blank,true");
        CHECK_EQ(page->string("reached('url')"), "1the page,true");
        CHECK_EQ(page->string("reached('allowed')"), "allowed,true");
        CHECK_EQ(page->string("reached('sandboxed')"), "SecurityError,false");
        CHECK_EQ(page->string("reached('data')"), "SecurityError,false");
        CHECK_EQ(page->string("reached('file')"), "SecurityError,false");
        CHECK_EQ(page->string("reached('failed')"), "SecurityError,false");
        // The two fetched frames reach neither the page nor the page's own
        // frames, and each reaches the frame it made itself.
        CHECK_EQ(page->string("said.join('|')"), "SecurityError,SecurityError,null,true,SecurityError|SecurityError,SecurityError,null,true,SecurityError");
        // A message to the sender's own origin arrives from the frame that
        // has it and from no other.
        CHECK_EQ(page->string("own.join('|')"), "own true the page");
        // The page is not of the origin of the frames inside another's.
        CHECK_EQ(page->string("tries(function () { return document.getElementById('data').contentWindow.frames[0].document; })"), "SecurityError");
        // A Blob's document has the origin of the page that made its URL.
        page->eval("var held = document.createElement('iframe'); held.id = 'blob';"
                   "held.src = URL.createObjectURL(new Blob(['<script>var secret = \"blob\" + parent.secret;<' + '/script>'], { type: 'text/html' })); document.documentElement.append(held);");
        page->realm->run_pending();
        CHECK_EQ(page->string("reached('blob')"), "blobthe page,true");
        // An srcdoc given to a frame that showed another origin's document.
        page->eval("document.getElementById('data').srcdoc = '<script>var secret = \"moved\";<' + '/script>';");
        page->realm->run_pending();
        CHECK_EQ(page->string("reached('data')"), "moved,true");
    }
}

// navigator.sendBeacon(): a POST with the page's cookies, of each kind of
// body with the type it implies, sent as it is called, so that one from
// pagehide or unload is sent too; as is a fetch() with keepalive.
void test_beacons()
{
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html><script>
function tries(f) { try { return String(f()); } catch (e) { return e.name; } }
addEventListener('pagehide', function () { navigator.sendBeacon('/hidden', 'bye'); fetch('/plain'); fetch('/kept', { method: 'POST', body: 'kept', keepalive: true }); });
addEventListener('unload', function () { navigator.sendBeacon('/gone'); });
</script>)HTML");
    page->load();
    auto const sent = [&page](std::string const& script) {
        page->requests.clear();
        std::string answer = page->string("tries(function () { return " + script + "; })");
        for (std::string const& request : page->requests)
            answer += " | " + request;
        return answer;
    };
    CHECK_EQ(sent("navigator.sendBeacon('/b')"), "true | POST https://example.test/b");
    CHECK_EQ(sent("navigator.sendBeacon('/b', null)"), "true | POST https://example.test/b");
    CHECK_EQ(sent("navigator.sendBeacon('https://other.test/b', 'text')"), "true | POST https://other.test/b text");
    CHECK_EQ(sent("navigator.sendBeacon('/b', new URLSearchParams({ a: 1, b: 'c d' }))"), "true | POST https://example.test/b a=1&b=c+d");
    CHECK_EQ(sent("navigator.sendBeacon('/b', new Uint8Array([104, 105]))"), "true | POST https://example.test/b hi");
    CHECK_EQ(sent("navigator.sendBeacon('/b', new Uint8Array([104, 105]).buffer)"), "true | POST https://example.test/b hi");
    CHECK_EQ(sent("navigator.sendBeacon('/b', new Blob(['{}'], { type: 'application/json' }))"), "true | POST https://example.test/b {}");
    // Another site is asked first about a type a form could not send.
    CHECK_EQ(sent("navigator.sendBeacon('https://other.test/b', new Blob(['{}'], { type: 'application/json' }))"), "true | OPTIONS https://other.test/b (no credentials)");
    CHECK_EQ(sent("navigator.sendBeacon('https://other.test/b', new Blob(['x'], { type: 'text/plain' }))"), "true | POST https://other.test/b x");
    // What cannot be sent.
    CHECK_EQ(sent("navigator.sendBeacon()"), "TypeError");
    CHECK_EQ(sent("navigator.sendBeacon('https://')"), "TypeError");
    CHECK_EQ(sent("navigator.sendBeacon('data:text/plain,x')"), "TypeError");
    CHECK_EQ(sent("navigator.sendBeacon('/b', new ReadableStream())"), "TypeError");
    CHECK_EQ(sent("navigator.sendBeacon('/b', 'x'.repeat(65537))"), "false");
    // (The room is given back once each is answered.)
    CHECK_EQ(sent("navigator.sendBeacon('/b', new Uint8Array(65536)) + ' ' + navigator.sendBeacon('/b', 'x')").substr(0, 9), "true true");
    // The limit is the same for fetch() with keepalive.
    page->eval("var told = []; fetch('/big', { method: 'POST', body: 'x'.repeat(65537), keepalive: true }).catch(function (e) { told.push(e.name); });");
    page->realm->run_pending();
    CHECK_EQ(page->string("told.join()"), "TypeError");
    // As the page goes: the fetch without keepalive waits for a turn of the
    // page's that never comes.
    page->requests.clear();
    page->realm->unload();
    std::string left;
    for (std::string const& request : page->requests)
        left += request + "|";
    CHECK_EQ(left, "POST https://example.test/hidden bye|POST https://example.test/kept kept|POST https://example.test/gone|");
}

// The Origin interface (HTML §7.1.1): an origin as an object. `new Origin()`
// is a fresh opaque origin; Origin.from reads one out of a URL string, a URL,
// an Origin, a hyperlink element (<a>, <area>, the SVG <a> by its href or
// xlink:href), a message a window posted and a window of the caller's origin,
// and throws a TypeError for anything else. Opaque origins compare by
// identity, which a document keeps for its own origin and a message carries
// from its sender; isSameSite compares the scheme and the registrable domain.
// The SVG <a>'s href is an SVGAnimatedString reflecting the attribute.
void test_the_origin_interface()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        // The iframe with the id "opaque" shows a document of an opaque
        // origin, as a data: URL's document is.
        dom::Attr const* const id = iframe.find_attribute("id");
        bool const opaque = id && id->value == "opaque";
        answer.url = *net::parse_url(opaque ? "data:text/html,frame" : "about:srcdoc");
        answer.origin = opaque ? answer.url : base;
        answer.srcdoc = !opaque;
        if (policy)
            answer.policy = *policy;
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<script>var messages = []; addEventListener('message', function (e) { messages.push({ data: e.data, origin: Origin.from(e) }); });</script>
<svg><a id=parsedLink xlink:href="https://parsed.example/"></a></svg>
<iframe id=same srcdoc="<script>parent.postMessage('same', '*');</script>"></iframe>
<iframe id=opaque srcdoc="<script>var received = []; addEventListener('message', function (e) { received.push({ data: e.data, origin: Origin.from(e) }); }); postMessage('first', '*'); postMessage('second', '*');</script>"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    // No script of the page reaches a window of another origin until a window
    // proxy guards it, so the page is handed the opaque frame's window here,
    // as a message's source would hand it, and posts it a message.
    dom::Node* const opaque_node = page->realm->node_of(page->eval("document.getElementById('opaque')").value);
    bindings::Realm* const opaque_realm = opaque_node && opaque_node->is_element()
        ? page->realm->frame_realm(*static_cast<dom::Element*>(opaque_node))
        : nullptr;
    CHECK(opaque_realm != nullptr);
    if (!opaque_realm)
        return;
    js::Interpreter& interpreter = page->realm->interpreter();
    page->realm->window()->put(interpreter.key("opaqueWindow"), js::Value::object(opaque_realm->window()), js::default_attributes);
    page->eval("opaqueWindow.postMessage('from the page', '*');");
    page->realm->run_pending();
    // A boolean from a script run in the opaque frame's own realm.
    auto const in_opaque_frame = [&opaque_realm](std::string_view source) {
        js::Outcome const outcome = opaque_realm->run(source, "<test>");
        return outcome.ok && outcome.value.is_boolean() && outcome.value.as_boolean();
    };

    // The constructor: a new opaque origin each time, same origin and same
    // site with itself alone.
    CHECK(page->boolean("typeof Origin === 'function' && new Origin().opaque === true && Object.prototype.toString.call(new Origin()) === '[object Origin]'"));
    CHECK(page->boolean("(function () { var a = new Origin(), b = new Origin(); return a.isSameOrigin(a) && a.isSameSite(a) && !a.isSameOrigin(b) && !a.isSameSite(b); })()"));
    // Strings, parsed as URLs: tuple origins compare by scheme, host and port;
    // sites by the scheme and the registrable domain.
    CHECK(page->boolean("(function () { var a = Origin.from('https://a.example'); return !a.opaque"
                        " && a.isSameOrigin(Origin.from('https://a.example:443/path?q#f'))"
                        " && !a.isSameOrigin(Origin.from('https://a.example:8443'))"
                        " && !a.isSameOrigin(Origin.from('https://b.a.example'))"
                        " && a.isSameSite(Origin.from('https://b.a.example')) && Origin.from('https://b.a.example').isSameSite(Origin.from('https://c.a.example:99'))"
                        " && !a.isSameSite(Origin.from('https://b.example')) && !a.isSameSite(Origin.from('https://a.b.example'))"
                        " && !Origin.from('http://a.example').isSameOrigin(a) && !Origin.from('http://a.example').isSameSite(a); })()"));
    CHECK(page->boolean("Origin.from('https://\xC3\xBCmlauted.example').isSameOrigin(Origin.from('https://xn--mlauted-m2a.example'))"
                        " && Origin.from('https://user:pass@site.example').isSameOrigin(Origin.from('https://site.example'))"
                        " && Origin.from('blob:https://example.com/some-guid').isSameOrigin(Origin.from('https://example.com'))"
                        " && Origin.from('https://127.0.0.1/').isSameSite(Origin.from('https://127.0.0.1:8080/'))"
                        " && !Origin.from('https://127.0.0.1/').isSameSite(Origin.from('https://127.0.0.2/'))"
                        " && Origin.from('https://[::1]/').isSameOrigin(Origin.from('https://[0::1]:443'))"));
    // An opaque origin from a string is a new one each time, kept by an
    // Origin made from it.
    CHECK(page->boolean("(function () { var d = Origin.from('data:text/plain,x'); return d.opaque && d.isSameOrigin(d) && d.isSameSite(d)"
                        " && !d.isSameOrigin(Origin.from('data:text/plain,x')) && !d.isSameSite(Origin.from('data:text/plain,x'))"
                        " && Origin.from(d).isSameOrigin(d) && Origin.from(d) !== d"
                        " && Origin.from('weird-protocol:whatever').opaque && Origin.from('blob:weird-protocol:whatever').opaque"
                        " && Origin.from('file:///path/to/a/file.txt').opaque && Origin.from('about:blank').opaque; })()"));
    // A URL object's origin.
    CHECK(page->boolean("Origin.from(new URL('https://site.example:123/p')).isSameOrigin(Origin.from('https://site.example:123')) && Origin.from(new URL('about:blank')).opaque"));
    // Everything else throws this realm's TypeError: values that are not
    // platform objects, strings that do not parse, a String object, a
    // Location, a constructed MessageEvent, elements with no URL.
    CHECK(page->boolean("[null, undefined, 1, 1.1, true, {}, Object, Origin, Origin.from, '', 'not-valid', new String('https://a.example'), location,"
                        " new MessageEvent('message', { origin: 'https://example.test' }), document.createElement('a'), document.createElement('area'),"
                        " document.createElement('div'), document.createElementNS('http://www.w3.org/2000/svg', 'a'),"
                        " document.createElementNS('http://www.w3.org/1998/Math/MathML', 'a')].every(function (value) {"
                        " try { Origin.from(value); } catch (e) { return e instanceof TypeError; } return false; })"));
    // An element that is not a hyperlink element gives no origin, whatever
    // its href attribute holds: a <div>, a <link>, the SVG <use>, the MathML
    // <a>.
    CHECK(page->boolean("(function () { var div = document.createElement('div'), link = document.createElement('link');"
                        " var use = document.createElementNS('http://www.w3.org/2000/svg', 'use'), math = document.createElementNS('http://www.w3.org/1998/Math/MathML', 'mi');"
                        " return [div, link, use, math].every(function (element) { element.setAttribute('href', 'https://site.example/');"
                        " try { Origin.from(element); } catch (e) { return e instanceof TypeError; } return false; }); })()"));
    CHECK(page->boolean("(function () { try { new Origin().isSameOrigin({}); } catch (e) { return e instanceof TypeError; } return false; })()"));
    CHECK(page->boolean("(function () { try { Object.getOwnPropertyDescriptor(Origin.prototype, 'opaque').get.call({}); } catch (e) { return e instanceof TypeError; } return false; })()"));
    // <a> and <area>: the origin of the href resolved against the document,
    // an opaque one a new one each time.
    CHECK(page->boolean("(function () { var a = document.createElement('a'); a.href = 'https://site.example/x'; var relative = document.createElement('a'); relative.href = 'other.html';"
                        " var area = document.createElement('area'); area.href = 'data:,x';"
                        " return Origin.from(a).isSameOrigin(Origin.from('https://site.example')) && Origin.from(relative).isSameOrigin(Origin.from('https://example.test'))"
                        " && Origin.from(area).opaque && !Origin.from(area).isSameOrigin(Origin.from(area)); })()"));
    // The SVG <a>: href an SVGAnimatedString over the href attribute, read
    // from xlink:href when there is no href; the origin of what it reads.
    CHECK(page->boolean("(function () { var a = document.createElementNS('http://www.w3.org/2000/svg', 'a');"
                        " if (!(a instanceof SVGAElement) || !(a instanceof SVGElement) || !(a.href instanceof SVGAnimatedString) || a.href.baseVal !== '') return false;"
                        " a.href.baseVal = 'https://site.example/y';"
                        " return a.getAttribute('href') === 'https://site.example/y' && a.href.baseVal === 'https://site.example/y' && a.href.animVal === 'https://site.example/y'"
                        " && Origin.from(a).isSameOrigin(Origin.from('https://site.example')); })()"));
    CHECK(page->boolean("(function () { var a = document.createElementNS('http://www.w3.org/2000/svg', 'a');"
                        " a.setAttributeNS('http://www.w3.org/1999/xlink', 'xlink:href', 'https://other.example/');"
                        " if (a.href.baseVal !== 'https://other.example/' || !Origin.from(a).isSameOrigin(Origin.from('https://other.example'))) return false;"
                        " a.setAttribute('href', 'data:,z'); return a.href.baseVal === 'data:,z' && Origin.from(a).opaque; })()"));
    CHECK(page->boolean("(function () { var parsed = document.getElementById('parsedLink');"
                        " return parsed.href.baseVal === 'https://parsed.example/' && Origin.from(parsed).isSameOrigin(Origin.from('https://parsed.example')); })()"));
    // An attribute in no namespace named xlink:href is not the XLink href.
    CHECK(page->boolean("(function () { var a = document.createElementNS('http://www.w3.org/2000/svg', 'a'); a.setAttribute('xlink:href', 'https://nonamespace.example/');"
                        " if (a.getAttribute('xlink:href') !== 'https://nonamespace.example/' || a.href.baseVal !== '') return false;"
                        " try { Origin.from(a); } catch (e) { return e instanceof TypeError; } return false; })()"));
    // baseVal writes the attribute it reflects: xlink:href while the element
    // has no href, and href once it has one.
    CHECK(page->boolean("(function () { var holder = document.createElement('div'); holder.innerHTML = '<svg><a xlink:href=\"https://parsed.example/\"></a></svg>';"
                        " var a = holder.firstChild.firstChild; a.href.baseVal = 'https://written.example/';"
                        " if (a.attributes.length !== 1 || a.getAttributeNS('http://www.w3.org/1999/xlink', 'href') !== 'https://written.example/' || a.hasAttribute('href')) return false;"
                        " a.setAttribute('href', 'https://both.example/'); a.href.baseVal = 'https://href.example/';"
                        " return a.attributes.length === 2 && a.getAttribute('href') === 'https://href.example/'"
                        " && a.getAttributeNS('http://www.w3.org/1999/xlink', 'href') === 'https://written.example/' && a.href.animVal === 'https://href.example/'; })()"));
    // href is one SVGAnimatedString for the element's life, kept through
    // collections while nothing else holds it.
    CHECK(page->boolean("(function () { var a = document.createElementNS('http://www.w3.org/2000/svg', 'a'); a.href.expando = 'kept';"
                        " for (var i = 0; i < 64; i++) [i, {}]; var first = a.href; a.setAttribute('href', 'https://same.example/');"
                        " return a.href === first && first.expando === 'kept' && first.baseVal === 'https://same.example/'; })()"));
    // Every SVGAnimatedString is the one interface, whatever attribute it
    // reflects: className over class, a <use>'s href with its XLink form.
    CHECK(page->boolean("(function () { var ns = 'http://www.w3.org/2000/svg'; var use = document.createElementNS(ns, 'use'); var a = document.createElementNS(ns, 'a');"
                        " var proto = SVGAnimatedString.prototype;"
                        " if (Object.getPrototypeOf(use.className) !== proto || Object.getPrototypeOf(use.href) !== proto || Object.getPrototypeOf(a.href) !== proto"
                        " || Object.getPrototypeOf(a.target) !== proto || String(a.target) !== '[object SVGAnimatedString]') return false;"
                        " use.className.baseVal = 'one two'; use.setAttributeNS('http://www.w3.org/1999/xlink', 'xlink:href', '#old');"
                        " if (use.getAttribute('class') !== 'one two' || use.className.animVal !== 'one two' || use.href.baseVal !== '#old') return false;"
                        " use.href.baseVal = '#new';"
                        " return use.getAttributeNS('http://www.w3.org/1999/xlink', 'href') === '#new' && !use.hasAttribute('href') && use.className === use.className; })()"));
    // A viewBox's rectangle is one object that follows the attribute, all
    // zeros without it; writing a number of baseVal writes the attribute
    // and animVal refuses.
    CHECK(page->boolean("(function () { var svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg'); var base = svg.viewBox.baseVal;"
                        " if (!(base instanceof SVGRect) || base !== svg.viewBox.baseVal || base.width !== 0 || svg.hasAttribute('viewBox')) return false;"
                        " svg.setAttribute('viewBox', '1 2 3 4'); if (base.x !== 1 || base.height !== 4 || svg.viewBox.animVal.right !== 4) return false;"
                        " base.width = 30; if (svg.getAttribute('viewBox') !== '1 2 30 4') return false;"
                        " try { svg.viewBox.animVal.x = 5; return false; } catch (e) { if (e.name !== 'NoModificationAllowedError') return false; }"
                        " svg.removeAttribute('viewBox'); return base.x === 0 && base.width === 0 && svg.viewBox.animVal.x === 0; })()"));
    // preserveAspectRatio: either number written writes the attribute whole.
    CHECK(page->boolean("(function () { var svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg'); var ratio = svg.preserveAspectRatio.baseVal;"
                        " ratio.align = SVGPreserveAspectRatio.SVG_PRESERVEASPECTRATIO_XMAXYMIN; if (svg.getAttribute('preserveAspectRatio') !== 'xMaxYMin') return false;"
                        " ratio.meetOrSlice = SVGPreserveAspectRatio.SVG_MEETORSLICE_SLICE;"
                        " if (svg.getAttribute('preserveAspectRatio') !== 'xMaxYMin slice' || ratio.align !== 4 || ratio.meetOrSlice !== 2) return false;"
                        " try { ratio.align = 11; return false; } catch (e) { if (e.name !== 'NotSupportedError') return false; }"
                        " try { svg.preserveAspectRatio.animVal.align = 2; return false; } catch (e) { return e.name === 'NoModificationAllowedError'; } })()"));
    // A points list: its points are objects of their places that follow
    // the attribute and write it; the operations edit the list; what is
    // not a list of numbers is no points.
    CHECK(page->boolean("(function () { var poly = document.createElementNS('http://www.w3.org/2000/svg', 'polygon'); poly.setAttribute('points', '1,2 3,4');"
                        " var list = poly.points; var first = list.getItem(0);"
                        " if (list.numberOfItems !== 2 || first !== list[0] || first.x !== 1 || first.y !== 2) return false;"
                        " first.x = 10; if (poly.getAttribute('points') !== '10,2 3,4') return false;"
                        " poly.setAttribute('points', '7,8 3,4'); if (first.x !== 7 || first.y !== 8) return false;"
                        " var made = new DOMPoint(5, 6); var appended = list.appendItem(made);"
                        " if (appended === made || appended.x !== 5 || list.numberOfItems !== 3 || poly.getAttribute('points') !== '7,8 3,4 5,6') return false;"
                        " list.insertItemBefore(new DOMPoint(0, 0), 0); list.replaceItem(new DOMPoint(9, 9), 1); var removed = list.removeItem(2);"
                        " if (poly.getAttribute('points') !== '0,0 9,9 5,6' || removed.x !== 3 || removed.y !== 4) return false;"
                        " try { list.appendItem({ x: 1, y: 1 }); return false; } catch (e) { if (!(e instanceof TypeError)) return false; }"
                        " try { list.getItem(3); return false; } catch (e) { if (e.name !== 'IndexSizeError') return false; }"
                        " try { poly.animatedPoints.clear(); return false; } catch (e) { if (e.name !== 'NoModificationAllowedError') return false; }"
                        " list.initialize(new DOMPoint(1, 1)); if (poly.getAttribute('points') !== '1,1') return false;"
                        " list.clear(); if (list.numberOfItems !== 0) return false;"
                        " poly.setAttribute('points', '0,0 100,0 INVALID'); return list.numberOfItems === 0; })()"));
    // currentScale and currentTranslate: an outermost <svg>'s own, the
    // point one object; an <svg> inside another has neither.
    CHECK(page->boolean("(function () { var ns = 'http://www.w3.org/2000/svg'; var outer = document.createElementNS(ns, 'svg'); var inner = document.createElementNS(ns, 'svg');"
                        " outer.appendChild(inner); document.body.appendChild(outer); var point = outer.currentTranslate;"
                        " outer.currentScale = 2; point.x = 42; inner.currentScale = 5;"
                        " var ok = outer.currentScale === 2 && outer.currentTranslate === point && outer.currentTranslate.x === 42 && inner.currentScale === 1;"
                        " outer.remove(); return ok; })()"));
    // Path data as segments: as written, or normalized to absolute M, L,
    // C and Z; setPathData writes the d attribute, stops at what is no
    // segment, and removes the attribute when nothing is left.
    CHECK(page->boolean("(function () { var path = document.createElementNS('http://www.w3.org/2000/svg', 'path'); path.setAttribute('d', 'm 10 20 h 30 q 10 10 20 0 z');"
                        " var written = path.getPathData(); var plain = path.getPathData({ normalize: true });"
                        " if (written.length !== 4 || written[0].type !== 'm' || written[1].type !== 'h' || written[1].values.length !== 1 || written[1].values[0] !== 30) return false;"
                        " if (plain.map(function (s) { return s.type; }).join('') !== 'MLCZ' || plain[1].values.join() !== '40,20' || plain[2].values.slice(4).join() !== '60,20') return false;"
                        " path.setPathData([{ type: 'M', values: [0, 0] }, { type: 'a', values: [5, 5, 0, true, false, 10, 0] }, { type: 'z', values: [] }]);"
                        " if (path.getAttribute('d') !== 'M 0 0 a 5 5 0 1 0 10 0 Z') return false;"
                        " path.setPathData([{ type: 'M', values: [1, 2] }, { type: 'L', values: [3] }, { type: 'L', values: [5, 6] }]);"
                        " if (path.getAttribute('d') !== 'M 1 2') return false;"
                        " path.setPathData([{ type: 'L', values: [1, 2] }]); if (path.hasAttribute('d')) return false;"
                        " try { path.setPathData([{ type: 'M' }]); return false; } catch (e) { if (!(e instanceof TypeError)) return false; }"
                        " path.setAttribute('d', 'M 0 0 L 10 0 L 10 10'); var at = path.getPathSegmentAtLength(15);"
                        " return at.type === 'L' && at.values.join() === '10,10' && path.getPathSegmentAtLength(0).type === 'M'"
                        " && document.createElementNS('http://www.w3.org/2000/svg', 'path').getPathSegmentAtLength(1) === null; })()"));
    // A transform put into a list keeps its kind and its numbers; a list
    // takes list[i] = item; consolidate multiplies in the list's order.
    CHECK(page->boolean("(function () { var ns = 'http://www.w3.org/2000/svg'; var svg = document.createElementNS(ns, 'svg'); var g = document.createElementNS(ns, 'g');"
                        " var turn = svg.createSVGTransform(); turn.setRotate(30, 5, 6); var list = g.transform.baseVal; list.appendItem(turn);"
                        " if (g.getAttribute('transform') !== 'rotate(30 5 6)' || list[0].type !== SVGTransform.SVG_TRANSFORM_ROTATE) return false;"
                        " var move = svg.createSVGTransform(); move.setTranslate(1, 2); list[0] = move;"
                        " if (g.getAttribute('transform') !== 'translate(1 2)') return false;"
                        " try { list[0] = {}; return false; } catch (e) { if (!(e instanceof TypeError)) return false; }"
                        " g.setAttribute('transform', 'translate(100 50) scale(2 3) translate(25 75)'); var one = list.consolidate().matrix;"
                        " if (one.a !== 2 || one.d !== 3 || one.e !== 150 || one.f !== 275) return false;"
                        " var other = document.createElementNS(ns, 'g'); other.setAttribute('transform', 'skewX(10)'); list.appendItem(other.transform.baseVal[0]);"
                        " return list.numberOfItems === 2 && list[1].type === SVGTransform.SVG_TRANSFORM_SKEWX && list[1].angle === 10; })()"));
    // An SVG <a> has the parts of its href's URL, written back through the
    // href; an SVG <style> has its sheet; lengths that are not 0 when
    // absent read as what they are; rootElement is an SVG document's root.
    CHECK(page->boolean("(function () { var ns = 'http://www.w3.org/2000/svg'; var a = document.createElementNS(ns, 'a'); a.setAttribute('href', 'http://user@www.example.com:8080/p/q?x=1#frag');"
                        " if (a.protocol !== 'http:' || a.hostname !== 'www.example.com' || a.port !== '8080' || a.pathname !== '/p/q' || a.search !== '?x=1'"
                        " || a.hash !== '#frag' || a.username !== 'user' || a.origin !== 'http://www.example.com:8080') return false;"
                        " a.port = '81'; if (a.getAttribute('href') !== 'http://user@www.example.com:81/p/q?x=1#frag') return false;"
                        " var none = document.createElementNS(ns, 'a'); if (none.protocol !== '' || none.origin !== '') return false;"
                        " var filter = document.createElementNS(ns, 'filter'); var radial = document.createElementNS(ns, 'radialGradient'); var marker = document.createElementNS(ns, 'marker');"
                        " if (filter.x.baseVal.valueAsString !== '-10%' || filter.width.baseVal.valueAsString !== '120%' || radial.r.baseVal.valueAsString !== '50%'"
                        " || marker.markerWidth.baseVal.value !== 3 || marker.refX.baseVal.value !== 0) return false;"
                        " filter.setAttribute('x', '5'); if (filter.x.baseVal.value !== 5) return false;"
                        " var style = document.createElementNS(ns, 'style'); style.textContent = 'rect { fill: red }'; var svg = document.createElementNS(ns, 'svg'); svg.appendChild(style);"
                        " if (style.sheet !== null || style.disabled !== false) return false; document.body.appendChild(svg);"
                        " var ok = style.sheet instanceof CSSStyleSheet && style.sheet.cssRules.length === 1 && style.disabled === false; style.disabled = true;"
                        " ok = ok && style.sheet.disabled === true && style.disabled === true; svg.remove();"
                        " return ok && document.rootElement === null; })()"));
    // A tabindex outside a long's range is none; an element that is never
    // rendered takes no focus, nor does anything inside one.
    CHECK(page->boolean("(function () { var ns = 'http://www.w3.org/2000/svg'; var svg = document.createElementNS(ns, 'svg'); document.body.appendChild(svg);"
                        " svg.innerHTML = '<rect id=\"shown\" tabindex=\"0\" width=\"5\" height=\"5\"/><defs tabindex=\"0\"><rect id=\"kept\" tabindex=\"0\"/></defs><g id=\"big\" tabindex=\"9999999999\"/>';"
                        " var shown = svg.querySelector('#shown'), defs = svg.querySelector('defs'), kept = svg.querySelector('#kept'), big = svg.querySelector('#big');"
                        " shown.focus(); var first = document.activeElement === shown; defs.focus(); var second = document.activeElement === shown;"
                        " kept.focus(); var third = document.activeElement === shown; big.focus(); var fourth = document.activeElement === shown;"
                        " shown.blur(); svg.remove(); return first && second && third && fourth && big.tabIndex === -1; })()"));
    // A window of this origin: its document's origin; an Origin made by
    // another realm's from is that realm's, and compares all the same.
    CHECK(page->boolean("!Origin.from(window).opaque && Origin.from(window).isSameOrigin(Origin.from('https://example.test'))"
                        " && Origin.from(document.getElementById('same').contentWindow).isSameOrigin(Origin.from(window))"));
    CHECK(page->boolean("(function () { var other = document.getElementById('same').contentWindow; var made = other.Origin.from('https://a.example');"
                        " return made instanceof other.Origin && !(made instanceof Origin) && made.isSameOrigin(Origin.from('https://a.example')); })()"));
    // A window of another origin gives this caller no origin.
    CHECK(page->boolean("(function () { try { Origin.from(opaqueWindow); } catch (e) { return e instanceof TypeError; } return false; })()"));
    // A document of an opaque origin keeps one identity for it, in its own
    // Origin.from and in every message it posts.
    CHECK(in_opaque_frame("(function () { var a = Origin.from(globalThis), b = Origin.from(window); return a.opaque && a.isSameOrigin(b)"
                          " && !a.isSameOrigin(Origin.from('data:text/html,frame')); })()"));
    // Messages: the origin of the document whose window posted them, not the
    // receiver's.
    CHECK(page->boolean("messages.length === 1 && messages[0].data === 'same' && messages[0].origin.isSameOrigin(Origin.from(window))"));
    CHECK(in_opaque_frame("received.length === 3 && received[0].data === 'first' && received[0].origin.opaque"
                          " && received[0].origin.isSameOrigin(received[1].origin) && received[1].origin.isSameOrigin(Origin.from(window))"));
    CHECK(in_opaque_frame("received[2].data === 'from the page' && !received[2].origin.opaque && received[2].origin.isSameOrigin(Origin.from('https://example.test'))"));
    CHECK_EQ(page->console, "");
    page.reset();
}

// Attributes in namespaces (DOM §4.9): setAttributeNS validates and extracts
// the namespace, prefix and local name and keeps all three; the NS methods
// find an attribute by its namespace and local name, the others the first by
// its qualified name.
void test_attributes_in_namespaces()
{
    auto page = loaded("<!DOCTYPE html><p></p>");
    CHECK(page->boolean("(function () { var e = document.createElement('p'); e.setAttributeNS('http://www.w3.org/1999/xlink', 'xlink:href', 'v'); var attr = e.attributes[0];"
                        " return e.attributes.length === 1 && attr.namespaceURI === 'http://www.w3.org/1999/xlink' && attr.prefix === 'xlink' && attr.localName === 'href'"
                        " && attr.name === 'xlink:href' && e.getAttributeNames()[0] === 'xlink:href'; })()"));
    // By namespace and local name: a second prefix sets the same attribute
    // and keeps the first prefix.
    CHECK(page->boolean("(function () { var e = document.createElement('p'); e.setAttributeNS('ns', 'a:x', '1'); e.setAttributeNS('ns', 'b:x', '2'); e.setAttributeNS(null, 'x', '3');"
                        " if (e.attributes.length !== 2 || e.attributes[0].prefix !== 'a' || e.getAttributeNS('ns', 'x') !== '2' || e.getAttributeNS('', 'x') !== '3') return false;"
                        " if (e.getAttributeNS('ns', 'a:x') !== null || !e.hasAttributeNS('ns', 'x') || e.hasAttributeNS('other', 'x')) return false;"
                        " e.removeAttributeNS('ns', 'x'); e.setAttributeNS('ns', 'c:x', '4'); e.removeAttributeNS('ns', 'x'); return e.attributes.length === 1 && e.getAttributeNS(null, 'x') === '3'; })()"));
    // By qualified name: the first attribute that has it, in any namespace.
    CHECK(page->boolean("(function () { var e = document.createElement('p'); e.setAttributeNS('ns', 'a:x', '1'); e.setAttributeNS('other', 'x', '2');"
                        " if (e.getAttribute('a:x') !== '1' || e.getAttribute('x') !== '2' || !e.hasAttribute('a:x')) return false;"
                        " e.setAttribute('a:x', 'changed'); if (e.attributes.length !== 2 || e.getAttributeNS('ns', 'x') !== 'changed') return false;"
                        " e.removeAttribute('a:x'); return e.attributes.length === 1 && e.getAttributeNS('other', 'x') === '2'; })()"));
    // The exceptions of validate and extract.
    CHECK(page->boolean("(function () { var e = document.createElement('p'); function thrown(namespace, name) { try { e.setAttributeNS(namespace, name, 'v'); } catch (x) { return x.name; } return 'none'; }"
                        " return thrown(null, 'a:b') === 'NamespaceError' && thrown('ns', 'xml:b') === 'NamespaceError' && thrown('ns', 'xmlns') === 'NamespaceError'"
                        " && thrown('http://www.w3.org/2000/xmlns/', 'a:b') === 'NamespaceError' && thrown('ns', 'b:') === 'InvalidCharacterError'"
                        " && thrown('ns', ':b') === 'InvalidCharacterError' && thrown('http://www.w3.org/XML/1998/namespace', 'a:b') === 'none'"
                        " && thrown('http://www.w3.org/2000/xmlns/', 'xmlns:a') === 'none' && e.attributes.length === 2; })()"));
    CHECK_EQ(page->console, "");
    page.reset();
}

// A host for the frame tests below: an srcdoc's text, of its parent's origin;
// a src, or a URL the frame navigates to, from `documents` by URL without the
// fragment, of that URL's origin; nothing for the rest.
bindings::HostHooks hooks_serving(std::map<std::string, std::string> const& documents)
{
    bindings::HostHooks hooks;
    hooks.frame_document = [&documents](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const& ancestors,
                               std::optional<net::Url> const& target) -> std::optional<bindings::FrameDocument> {
        bindings::FrameDocument answer;
        answer.content_type = "text/html";
        if (policy)
            answer.policy = *policy;
        dom::Attr const* const srcdoc = target ? nullptr : iframe.find_attribute("srcdoc");
        if (srcdoc) {
            answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
            answer.url = *net::parse_url("about:srcdoc");
            answer.origin = ancestors.empty() ? base : ancestors.back().origin;
            answer.srcdoc = true;
            return answer;
        }
        dom::Attr const* const src = iframe.find_attribute("src");
        std::optional<net::Url> const url = target ? target : src ? net::parse_url(src->value, &base) : std::nullopt;
        if (!url)
            return std::nullopt;
        auto const it = documents.find(url->serialize(true));
        if (it == documents.end())
            return std::nullopt;
        answer.bytes.assign(it->second.begin(), it->second.end());
        answer.url = *url;
        answer.origin = *url;
        return answer;
    };
    return hooks;
}

// The tab's history: a document going between its own places keeps its
// scripts and hears of it; a frame's places are steps of the same history.
void test_session_history()
{
    std::map<std::string, std::string> documents { { "https://example.test/one.html", "<!DOCTYPE html><p>one" },
        { "https://example.test/two.html", "<!DOCTYPE html><p>two" } };
    Page page("<!DOCTYPE html><iframe id=f src=/one.html></iframe>", "https://example.test/page.html", hooks_serving(documents));
    page.load();
    auto const settle = [&page] {
        for (int i = 0; i < 3; ++i)
            page.realm->run_pending();
    };
    page.eval("var heard = []; addEventListener('popstate', function (e) { heard.push('pop:' + JSON.stringify(e.state) + ':' + e.hasUAVisualTransition); });"
              " addEventListener('hashchange', function (e) { heard.push('hash:' + e.newURL.split('#')[1]); });"
              " history.replaceState(0, ''); history.pushState({ at: 1 }, '', '?first'); history.pushState({ at: 2 }, '', '?second#part');");
    CHECK_EQ(page.number("history.length"), 3);
    page.eval("history.back(); heard.push('asked');");
    settle();
    CHECK_EQ(page.string("heard.join(' ') + ' ' + location.search + ' ' + history.state.at"), "asked pop:{\"at\":1}:false hash:undefined ?first 1");
    page.eval("heard = []; history.go(-5);");
    settle();
    CHECK_EQ(page.string("heard.join(' ') + location.search"), "?first");
    page.eval("history.go(1);");
    settle();
    CHECK_EQ(page.string("heard.join(' ')"), "pop:{\"at\":2}:false hash:part");
    // A new place drops what lay ahead.
    page.eval("history.go(-2);");
    settle();
    page.eval("history.pushState(null, '', '?other'); heard = [];");
    CHECK_EQ(page.number("history.length"), 2);
    // The frame goes on, and back: the page itself hears nothing.
    page.eval("f.contentWindow.location.href = '/two.html';");
    settle();
    CHECK_EQ(page.string("f.contentDocument.body.textContent + history.length"), "two3");
    page.eval("history.back();");
    settle();
    CHECK_EQ(page.string("f.contentDocument.body.textContent + history.length + location.search + heard.length"), "one3?other0");
    page.eval("history.forward();");
    settle();
    CHECK_EQ(page.string("f.contentDocument.body.textContent"), "two");
    // Gone from the page, it takes the steps only it had made with it.
    page.eval("f.remove();");
    CHECK_EQ(page.number("history.length"), 2);
}

// The realm of the frame of the page's iframe with this id, whatever its origin.
bindings::Realm* frame_realm_of(Page& page, std::string const& id)
{
    dom::Node* const node = page.realm->node_of(page.eval("document.getElementById('" + id + "')").value);
    return node && node->is_element() ? page.realm->frame_realm(static_cast<dom::Element&>(*node)) : nullptr;
}

// A string a realm answers, run there as the host runs script.
std::string string_in(bindings::Realm* realm, std::string_view source)
{
    if (!realm) {
        test::fail("no realm to evaluate: " + std::string(source), __FILE__, __LINE__);
        return "";
    }
    js::Outcome const outcome = realm->run(source, "<test>");
    if (!outcome.ok || !outcome.value.is_string()) {
        test::fail("not a string: " + std::string(source), __FILE__, __LINE__);
        return "";
    }
    return outcome.value.as_string()->to_utf8();
}

// A frame's navigable keeps one target name (HTML §7.3.1): its iframe's name
// attribute when the navigable is made, then whatever window.name sets, across
// every document the frame goes on to; the attribute changed later does not
// touch it. window.name is that name, and a window with no navigable — its
// frame removed, or gone on to another document, or its realm ended — has none
// to read or to set. The parent names its frames by it.
// window.open: _self, _parent and _top name a window here, and a frame's
// name is found in this window's frames, theirs, and the windows above;
// that window navigates and its proxy comes back, or null with noopener.
// A new window is the host's: none here means null and a console line; a
// host that opens windows is asked only on the reader's gesture, and a
// sandboxed document without popups asks nothing.
void test_window_open()
{
    std::map<std::string, std::string> documents;
    documents["https://example.test/dir/a.html"] = "<script>var which = 'a';</script>";
    documents["https://example.test/dir/b.html"] = "<script>var which = 'b';</script>";
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<iframe id=f name=first src="a.html"></iframe>
<iframe id=n srcdoc="<iframe name=inner src='a.html'></iframe>"></iframe>
<iframe id=s sandbox="allow-scripts" srcdoc="<p>boxed</p>"></iframe>)HTML",
        "https://example.test/dir/page.html", hooks_serving(documents));
    page->load();
    // _self and _top navigate this window through its host, and the window
    // itself comes back, with noopener too: nothing is opened by it.
    CHECK(page->boolean("window.open('b.html', '_self') === window"));
    CHECK(page->navigations.size() == 1 && page->navigations.back().serialize() == "https://example.test/dir/b.html");
    CHECK(page->boolean("window.open('b.html', '_top', 'noopener') === window"));
    CHECK_EQ(page->navigations.size(), std::size_t(2));
    // A frame by name, among this window's frames and their frames: the
    // frame navigates, in a task, and its proxy comes back at once.
    page->eval("var f = document.getElementById('f'); var fw = f.contentWindow; var opened = window.open('b.html', 'first');");
    CHECK(page->boolean("opened === fw"));
    page->realm->run_pending();
    CHECK(page->boolean("opened === fw && fw.which === 'b'"));
    page->eval("var innerOpened = window.open('b.html', 'inner');");
    page->realm->run_pending();
    CHECK(page->boolean("innerOpened === document.getElementById('n').contentWindow.frames[0] && innerOpened.which === 'b'"));
    // From a frame, _parent is the page, and a name is found up the tree.
    CHECK_EQ(string_in(frame_realm_of(*page, "n"), "String(window.open('b.html', '_parent') === parent)"), std::string("true"));
    CHECK_EQ(page->navigations.size(), std::size_t(3));
    CHECK_EQ(string_in(frame_realm_of(*page, "n"), "String(window.open('a.html', 'first') === parent.frames[0])"), std::string("true"));
    // A name found nowhere, _blank and no target at all ask the host for a
    // new window: none here, so null and a console line each.
    CHECK(page->boolean("window.open('b.html', 'nowhere') === null && window.open('b.html', '_blank') === null && window.open() === null"));
    CHECK(page->console.find("info:window.open blocked: https://example.test/dir/b.html|") != std::string::npos);
    CHECK(page->console.find("info:window.open blocked: about:blank|") != std::string::npos);
    // A sandboxed document without popups asks nothing.
    CHECK_EQ(string_in(frame_realm_of(*page, "s"), "String(window.open('b.html') === null)"), std::string("true"));
    CHECK(page->console.find("allows no popups") != std::string::npos);
    // A URL that does not parse is a SyntaxError.
    CHECK(page->boolean("(function () { try { window.open('https://exa mple/'); return false; } catch (e) { return e.name === 'SyntaxError'; } })()"));

    // A host that opens windows: asked only on the reader's gesture, with
    // the URL resolved and whether the referrer is to be kept back.
    bool active = false;
    std::vector<std::string> opened;
    bindings::HostHooks hooks;
    hooks.open_window = [&opened](net::Url const& url, std::string const& referrer, std::shared_ptr<bindings::OpenerLink> link, std::shared_ptr<net::PostedForm const> const&) {
        opened.push_back(url.serialize() + (referrer.empty() ? " noreferrer" : "") + (link ? "" : " noopener"));
    };
    hooks.user_activation = [&active] { return active; };
    Page popup("<!DOCTYPE html><p>x</p>", "https://example.test/dir/page.html", std::move(hooks));
    popup.load();
    CHECK(popup.boolean("window.open('b.html') === null"));
    CHECK(opened.empty());
    CHECK(popup.console.find("not from a gesture") != std::string::npos);
    active = true;
    CHECK(popup.boolean("window.open('b.html', '_blank', 'noreferrer') === null"));
    CHECK(popup.boolean("window.open('c.html', 'nowhere', 'noopener=1,width=100') === null"));
    // Without noopener, the new window's remote window comes back.
    CHECK(popup.boolean("var w = window.open(); w !== null && typeof w === 'object' && w.window === w && w.self === w && w.top === w"));
    CHECK_EQ(opened.size(), std::size_t(3));
    if (opened.size() == 3) {
        CHECK_EQ(opened[0], std::string("https://example.test/dir/b.html noreferrer noopener"));
        CHECK_EQ(opened[1], std::string("https://example.test/dir/c.html noopener"));
        CHECK_EQ(opened[2], std::string("about:blank"));
    }
}

// Who the reader's act counts for (HTML §6.4.1): the window it was in, the
// windows that one is inside, and those of its own origin inside it. And one
// window's use of it uses it up for all of them.
void test_user_activation_among_frames()
{
    std::vector<std::string> opened;
    bindings::HostHooks hooks;
    hooks.user_activation = [] { return false; };
    hooks.open_window = [&opened](net::Url const& url, std::string const&, std::shared_ptr<bindings::OpenerLink>, std::shared_ptr<net::PostedForm const> const&) {
        opened.push_back(url.serialize());
    };
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const src = iframe.find_attribute("src");
        std::optional<net::Url> const url = src ? net::parse_url(src->value, &base) : std::nullopt;
        if (!url)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.content_type = "text/html";
        if (policy)
            answer.policy = *policy;
        std::string const markup = url->serialize_path() == "/outer.html" ? "<p id=p>x</p><iframe id=inner src=https://example.test/leaf.html></iframe>" : "<p id=p>x</p>";
        answer.bytes.assign(markup.begin(), markup.end());
        answer.url = *url;
        answer.origin = *url;
        return answer;
    };
    Page page("<!DOCTYPE html><p id=p>x</p><iframe id=same src=/outer.html></iframe><iframe id=other src=https://other.test/leaf.html></iframe>",
        "https://example.test/dir/page.html", std::move(hooks));
    page.load();
    page.clock = 2000;
    page.realm->run_pending();
    auto const in_frame = [](bindings::Realm& of, char const* id) {
        return of.frame_realm(*static_cast<dom::Element*>(of.node_of(of.run(std::string("document.getElementById('") + id + "')", "<test>").value)));
    };
    bindings::Realm* const same = in_frame(*page.realm, "same");
    bindings::Realm* const other = in_frame(*page.realm, "other");
    CHECK(same && other);
    if (!same || !other)
        return;
    bindings::Realm* const inner = in_frame(*same, "inner");
    CHECK(inner != nullptr);
    if (!inner)
        return;
    auto const state = [&] {
        std::string out;
        for (bindings::Realm* const realm : { page.realm.get(), same, inner, other }) {
            auto const told = [realm](char const* what) { return js::Interpreter::to_boolean(realm->run(std::string("navigator.userActivation.") + what, "<test>").value); };
            out += told("isActive") ? "active " : told("hasBeenActive") ? "before " : "never ";
        }
        return out;
    };
    auto const press = [](bindings::Realm& realm) {
        realm.dispatch_mouse_event(*static_cast<dom::Element*>(realm.node_of(realm.run("document.getElementById('p')", "<test>").value)), "mousedown", {});
    };
    CHECK_EQ(state(), std::string("never never never never "));
    // In a frame of the page's origin: not in the other one beside it.
    press(*same);
    CHECK_EQ(state(), std::string("active active active never "));
    // One act, one window, whichever of them asks first.
    CHECK(js::Interpreter::to_boolean(page.realm->run("open('/one.html') !== null", "<test>").value));
    CHECK_EQ(state(), std::string("before before before never "));
    CHECK(js::Interpreter::to_boolean(same->run("open('/two.html') === null", "<test>").value));
    CHECK_EQ(opened.size(), std::size_t(1));
    // In the other origin's frame: the page around it hears, its own frames
    // do not.
    press(*other);
    CHECK_EQ(state(), std::string("active before before active "));
    page.clock += 4999;
    CHECK_EQ(state(), std::string("active before before active "));
    page.clock += 1;
    CHECK_EQ(state(), std::string("before before before before "));
    // On the page: its own origin's frames all the way down.
    press(*page.realm);
    CHECK_EQ(state(), std::string("active active active before "));

    // A document that follows one of its origin that the reader acted on.
    bindings::HostHooks next_hooks;
    next_hooks.user_activation = [] { return false; };
    next_hooks.activated_before = true;
    Page next("<!DOCTYPE html><p id=p>x</p>", "https://example.test/next.html", std::move(next_hooks));
    next.load();
    CHECK(next.boolean("navigator.userActivation.hasBeenActive && !navigator.userActivation.isActive"));
}

// A window a page opened and the page that opened it, each a realm of its
// own as two tabs' documents are: they reach each other through the link,
// as windows of other origins do.
void test_an_opened_window_and_its_opener()
{
    std::shared_ptr<bindings::OpenerLink> link;
    bindings::HostHooks opener_hooks;
    opener_hooks.open_window = [&link](net::Url const&, std::string const&, std::shared_ptr<bindings::OpenerLink> made, std::shared_ptr<net::PostedForm const> const&) { link = std::move(made); };
    Page opener("<!DOCTYPE html><p>opener</p>", "https://example.test/opener.html", std::move(opener_hooks));
    opener.load();
    CHECK(opener.boolean("var got = []; addEventListener('message', function (e) { got.push(e.data + ' from ' + e.origin + ' ' + (e.source === popup)); }); "
                         "var popup = window.open('https://other.test/popup.html'); popup !== null"));
    CHECK(link != nullptr);
    // Sent before the window has a document: kept for it.
    opener.eval("popup.postMessage('early', '*');");

    bool closed_asked = false;
    bool focused = false;
    bindings::HostHooks popup_hooks;
    popup_hooks.opener = link;
    popup_hooks.close_window = [&closed_asked] { closed_asked = true; };
    popup_hooks.focus_window = [&focused] { focused = true; };
    Page popup("<!DOCTYPE html><p>popup</p>", "https://other.test/popup.html", std::move(popup_hooks));
    popup.load();
    popup.eval("var heard = []; addEventListener('message', function (e) { heard.push(e.data + ' from ' + e.origin + ' ' + (e.source === opener)); });");
    for (int i = 0; i < 5; ++i)
        popup.realm->run_pending();
    CHECK_EQ(popup.string("heard.join()"), std::string("early from https://example.test true"));
    CHECK(popup.boolean("opener !== null && opener === window.opener && opener.closed === false"));
    // Another origin: the cross-origin members and nothing else.
    CHECK(popup.throws("opener.document").starts_with("SecurityError"));
    CHECK(opener.throws("popup.document").starts_with("SecurityError"));
    CHECK(opener.throws("popup.foo = 1").starts_with("SecurityError"));
    CHECK_EQ(opener.string("Object.getPrototypeOf(popup) === null ? 'null' : 'other'"), std::string("null"));
    // Each way, with the target origin checked where the message arrives.
    popup.eval("opener.postMessage('wrong place', 'https://nowhere.test'); opener.postMessage('hello', 'https://example.test');");
    for (int i = 0; i < 5; ++i)
        opener.realm->run_pending();
    CHECK_EQ(opener.string("got.join()"), std::string("hello from https://other.test true"));
    opener.eval("popup.postMessage({ n: 2 }, { targetOrigin: 'https://other.test' });");
    for (int i = 0; i < 5; ++i)
        popup.realm->run_pending();
    CHECK_EQ(popup.string("heard.length + ' ' + typeof heard[1]"), std::string("2 string"));
    // focus() and close() are the popup's host's to do; its closing is seen.
    opener.eval("popup.focus(); popup.close();");
    for (int i = 0; i < 5; ++i)
        popup.realm->run_pending();
    CHECK(focused);
    CHECK(closed_asked);
    CHECK(opener.boolean("popup.closed === false"));
    bindings::opened_window_closed(*link);
    CHECK(opener.boolean("popup.closed === true"));
    // opener = null disowns it for good.
    CHECK(popup.boolean("window.opener = null; window.opener === null"));
    opener.eval("popup.postMessage('after', '*');");
    for (int i = 0; i < 5; ++i)
        popup.realm->run_pending();
    CHECK_EQ(popup.string("String(heard.length)"), std::string("2"));
    // A window that is no opened one may not be closed by script.
    CHECK(opener.boolean("window.close(); true"));
    CHECK(opener.console.find("may close only the windows that were opened by them") != std::string::npos);
}

// The same two where each is in a process of its own: each has the link as its
// process does, and what one does to the other is a message between the two,
// which a process that is no longer ours may have written.
void test_an_opened_window_in_another_process()
{
    using Deed = bindings::WindowDeed;
    std::vector<Deed> from_opener;
    std::vector<Deed> from_popup;
    std::shared_ptr<bindings::OpenerLink> here;
    bindings::HostHooks opener_hooks;
    opener_hooks.open_window = [&here](net::Url const&, std::string const&, std::shared_ptr<bindings::OpenerLink> made, std::shared_ptr<net::PostedForm const> const&) { here = std::move(made); };
    Page opener("<!DOCTYPE html><p>opener</p>", "https://example.test/opener.html", std::move(opener_hooks));
    opener.load();
    opener.eval("var got = []; addEventListener('message', function (e) { got.push(e.data + ' from ' + e.origin + ' ' + (e.source === popup)); });"
                " var popup = window.open('https://other.test/popup.html'); popup.postMessage('early', '*');");
    bindings::opener_link_named(*here, { 1, 1 });
    bindings::opener_link_says(*here, false, [&](Deed deed) { from_opener.push_back(std::move(deed)); });
    CHECK(from_opener.size() == 1 && from_opener.front().what == Deed::What::There && from_opener.front().origin == "https://example.test" && !from_opener.front().to_opened);
    // What waited for the window goes after it, once it is known to be away.
    bindings::opener_link_side_is(*here, true, true);
    CHECK(from_opener.size() == 2 && from_opener.back().what == Deed::What::Message && from_opener.back().to_opened && from_opener.back().origin == "https://example.test");

    std::shared_ptr<bindings::OpenerLink> const there = bindings::make_opener_link_as({ { 1, 1 }, "https://example.test", 0 });
    bindings::opener_link_side_is(*there, false, true);
    bindings::opener_link_says(*there, true, [&](Deed deed) { from_popup.push_back(std::move(deed)); });
    bindings::HostHooks popup_hooks;
    popup_hooks.opener = there;
    Page popup("<!DOCTYPE html><p>popup</p>", "https://other.test/popup.html", std::move(popup_hooks));
    popup.load();
    popup.eval("var heard = [], last; addEventListener('message', function (e) { last = e.data; heard.push(e.data + ' from ' + e.origin + ' ' + (e.source === opener)); });"
               " addEventListener('messageerror', function (e) { heard.push('unreadable'); });");
    auto const settle = [](Page& page) {
        for (int i = 0; i < 5; ++i)
            page.realm->run_pending();
    };
    CHECK(from_popup.size() == 1 && from_popup.back().what == Deed::What::There && from_popup.back().to_opened && from_popup.back().origin.empty());
    bindings::opener_link_takes(there, from_opener.back());
    settle(popup);
    CHECK_EQ(popup.string("heard.join()"), std::string("early from https://example.test true"));
    popup.eval("opener.postMessage('hello', 'https://example.test'); opener.location = 'https://other.test/next'; opener.focus(); opener.close();");
    CHECK(from_popup.size() == 4 && from_popup[1].required == "https://example.test" && from_popup[2].what == Deed::What::Navigate
        && from_popup[2].address == "https://other.test/next" && from_popup[2].referrer == "https://other.test/popup.html" && from_popup[3].what == Deed::What::Focus);
    bindings::opener_link_takes(here, from_popup[1]);
    settle(opener);
    CHECK_EQ(opener.string("got.join()"), std::string("hello from https://other.test true"));
    // What is done to a window by what is no message of a window's does nothing.
    bindings::opener_link_takes(here, from_popup[2]);
    settle(opener);
    CHECK(opener.boolean("got.length === 1"));

    // Everything a message may be made of arrives as it was, and a buffer is
    // gone from where it came from.
    opener.eval("var whole = new ArrayBuffer(12), buffer = new ArrayBuffer(8, { maxByteLength: 16 }); new Uint8Array(whole)[5] = 9;"
                " var parts = { list: [1, , 'two'], map: new Map([['a', new Date(5)], [parts, 1]]), set: new Set([1n, -3n]), re: /a+/gi, whole: whole, view: new Uint16Array(whole, 4, 2),"
                " data: new DataView(whole, 3), buffer: buffer, tracks: new Uint8Array(buffer), error: new RangeError('far'), blob: new Blob(['abc'], { type: 'text/plain' }),"
                " file: new File(['d'], 'd.txt'), image: new ImageData(2, 3), no: undefined, nan: NaN }; parts.self = parts;"
                " popup.postMessage(parts, '*', [buffer]);");
    CHECK(opener.boolean("buffer.byteLength === 0 && whole.byteLength === 12"));
    Deed const parts = from_opener.back();
    bindings::opener_link_takes(there, parts);
    settle(popup);
    CHECK(popup.boolean("last.self === last && last.list.length === 3 && !(1 in last.list) && last.map.get('a').getTime() === 5 && last.set.has(-3n) && last.re.flags === 'gi'"));
    CHECK(popup.boolean("last.view.buffer === last.whole && last.view.length === 2 && last.view[0] === 0x900 && last.data.byteLength === 9 && last.buffer.maxByteLength === 16"
                        " && last.tracks.length === 8 && last.error instanceof RangeError && last.blob.size === 3 && last.file.name === 'd.txt' && last.image.height === 3 && last.nan !== last.nan"));
    // A picture whose buffer is gone is not sent at all.
    CHECK(opener.throws("var gone = new ImageData(2, 2); popup.postMessage(0, '*', [gone.data.buffer]); popup.postMessage(gone, '*')").starts_with("DataCloneError"));
    // One that cannot be read is told of.
    Deed broken = parts;
    broken.message.pop_back();
    bindings::opener_link_takes(there, broken);
    settle(popup);
    CHECK_EQ(popup.string("heard[heard.length - 1]"), std::string("unreadable"));
    // Any byte of it may be another: what comes of it is a message, or none.
    popup.eval("heard.length = 0; function walk(v, seen) { if (v === null || typeof v !== 'object' || seen.has(v)) return; seen.add(v); if (ArrayBuffer.isView(v)) { for (var i = 0; i < v.byteLength && i < 64; ++i)"
               " v.buffer && new Uint8Array(v.buffer)[i]; if (v.length) { v[0]; v[v.length - 1] = 1; } } if (v instanceof Map) v.forEach(function (x) { walk(x, seen); });"
               " for (var k in v) walk(v[k], seen); } addEventListener('message', function (e) { walk(e.data, new Set()); });");
    // (A collection at every allocation, as the pages here have, for some.)
    std::size_t tried = 0;
    for (std::size_t at = 0; at < parts.message.size(); ++at) {
        popup.realm->interpreter().heap().set_stress(at % 53 == 0);
        for (int const to : { 0, 1, 0x7F, 0xFF }) {
            Deed wrong = parts;
            if (wrong.message[at] == to)
                continue;
            wrong.message[at] = static_cast<std::uint8_t>(to);
            bindings::opener_link_takes(there, std::move(wrong));
            popup.realm->run_pending();
            ++tried;
        }
        if (at % 97 == 0) {
            Deed cut = parts;
            cut.message.resize(at);
            bindings::opener_link_takes(there, std::move(cut));
        }
    }
    popup.realm->interpreter().heap().set_stress(true);
    settle(popup);
    CHECK(tried > 1000 && popup.boolean("heard.length > 1000 && heard.indexOf('unreadable') >= 0"));

    // It lets go of its opener, which its opener is not kept from; a policy
    // cuts both off.
    popup.eval("opener = null;");
    CHECK(from_popup.back().what == Deed::What::Disowned && popup.boolean("opener === null") && opener.boolean("!popup.closed"));
    bindings::opener_link_cut(*here, false, true);
    std::size_t const said = from_opener.size();
    opener.eval("popup.postMessage('still', '*');");
    CHECK(from_opener.size() == said + 1);
    bindings::opener_link_cut(*here, true, false);
    opener.eval("popup.postMessage('no more', '*'); popup.location = 'https://other.test/'; popup.close();");
    CHECK(from_opener.size() == said + 1 && opener.boolean("popup.closed"));
}

// A popup whose Cross-Origin-Opener-Policy keeps other origins out has no opener.
void test_an_opener_policy_cuts_the_opener_off()
{
    std::shared_ptr<bindings::OpenerLink> link;
    bindings::HostHooks opener_hooks;
    opener_hooks.open_window = [&link](net::Url const&, std::string const&, std::shared_ptr<bindings::OpenerLink> made, std::shared_ptr<net::PostedForm const> const&) { link = std::move(made); };
    Page opener("<!DOCTYPE html><p>opener</p>", "https://example.test/opener.html", std::move(opener_hooks));
    opener.load();
    opener.eval("var popup = window.open('https://other.test/popup.html');");
    net::ContentSecurityPolicy policy(*net::parse_url("https://other.test/popup.html"));
    policy.set_cross_origin_policies({ { "Cross-Origin-Opener-Policy", "same-origin" } });
    bindings::HostHooks popup_hooks;
    popup_hooks.opener = link;
    popup_hooks.policy = &policy;
    Page popup("<!DOCTYPE html><p>popup</p>", "https://other.test/popup.html", std::move(popup_hooks));
    popup.load();
    CHECK(popup.boolean("window.opener === null"));
}

void test_a_navigable_keeps_its_target_name()
{
    std::map<std::string, std::string> documents;
    documents["https://example.test/dir/a.html"] = "<script>var which = 'a';</script>";
    documents["https://example.test/dir/b.html"] = "<script>var which = 'b';</script>";
    documents["https://example.test/dir/probe.html"] = "<script>var which = 'probe'; var oldName = parent.oldNameGetter.call(undefined); var ownName = window.name;</script>";
    documents["https://other.test/c.html"] = "<script>var which = 'c';</script>";
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<iframe id=f name=first src="a.html"></iframe><iframe id=g src="a.html"></iframe>
<iframe id=x name=cross src="https://other.test/c.html"></iframe>
<iframe id=n srcdoc="<iframe name=inner></iframe>"></iframe>)HTML",
        "https://example.test/dir/page.html", hooks_serving(documents));
    page->load();
    page->eval("var f = document.getElementById('f'), g = document.getElementById('g'), x = document.getElementById('x'), n = document.getElementById('n');"
               " var fw = f.contentWindow, gw = g.contentWindow, xw = x.contentWindow;");
    CHECK(page->boolean("fw.name === 'first' && gw.name === '' && window.first === fw"));

    // A name a script gives stays with the frame as it navigates.
    page->eval("fw.name = 'renamed'; gw.name = 'given'; f.src = 'b.html'; g.src = 'b.html';");
    page->realm->run_pending();
    CHECK(page->boolean("fw.which === 'b' && fw.name === 'renamed'"));
    CHECK(page->boolean("gw.which === 'b' && gw.name === 'given'"));
    CHECK(page->boolean("window.renamed === fw && window.given === gw && window.first === undefined"));

    // The attribute changed afterwards is not read again; the window the frame
    // left, still running while the next document parses, has no name.
    page->eval("f.setAttribute('name', 'attr'); var oldNameGetter = Object.getOwnPropertyDescriptor(fw, 'name').get; f.src = 'probe.html';");
    page->realm->run_pending();
    CHECK(page->boolean("fw.which === 'probe' && fw.name === 'renamed' && window.attr === undefined"));
    CHECK(page->boolean("fw.oldName === '' && fw.ownName === 'renamed'"));

    // Removed, the frame's window neither reads nor keeps a name; nor once its
    // realm has ended.
    CHECK(page->boolean("(function () { var held = gw; g.remove(); var a = held.name; held.name = 'again'; return a === '' && held.name === '' && g.getAttribute('name') === null; })()"));
    CHECK(page->boolean("gw.name = 'leak'; gw.name === ''"));

    // A frame of another origin is named by the name it gives itself too, as
    // browsers name it, and not by an empty one.
    string_in(frame_realm_of(*page, "x"), "window.name = 'secret'; ''");
    CHECK(page->boolean("window.secret === xw && window.cross === undefined"));

    // A frame removed takes its frames' navigables with it: their windows are
    // closed at once, with no parent, top or name, as the frame's own is —
    // read in the same script, before any of their realms has ended.
    CHECK_EQ(page->string("(function () { var nw = n.contentWindow, iw = nw.inner; n.remove();"
                          " return [nw.closed, iw.parent === null, iw.top === null, iw.closed, iw.name].join(':'); })()"),
        "true:true:true:true:");
    CHECK_EQ(page->console, "");
    page.reset();
}

// A frame navigates. In a frame's realm the Location's setters, assign,
// replace and reload, and the window's location setter, navigate that frame,
// not the page: the URL is parsed against the base of the document whose
// script asked, and one that does not parse throws a SyntaxError DOMException
// of the Location's realm. A change of the fragment alone updates the URL at
// once and fires hashchange when the fragment differs, keeping the document;
// anything else reopens the frame after the script, with one load event at
// the iframe, whose src stays as it was. Once the frame has navigated
// elsewhere, setting src or srcdoc to the value it already has takes it back
// to what the attribute names; and of two changes in one script the later is
// the one navigated to. Script that navigates from inside the frame is run in
// the frame's own realm, where the entry and the incumbent realm are one.
void test_a_frame_navigates()
{
    std::map<std::string, std::string> documents;
    documents["https://example.test/sub/first.html"] = "<script>var which = 'first';</script>";
    documents["https://example.test/sub/second.html"] = "<script>var which = 'second';</script>";
    documents["https://example.test/sub/third.html"] = "<script>var which = 'third, against the frame';</script>";
    documents["https://example.test/dir/third.html"] = "<script>var which = 'third'; var hashes = [];"
                                                       " addEventListener('hashchange', function () { hashes.push(location.hash); });</script>";
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<script>var loads = {}; document.addEventListener('load', function (e) { if (e.target.tagName === 'IFRAME') loads[e.target.id] = (loads[e.target.id] || 0) + 1; }, true);</script>
<iframe id=f src="/sub/first.html"></iframe>
<iframe id=g srcdoc="<script>var which = 'g';</script>"></iframe>)HTML",
        "https://example.test/dir/page.html", hooks_serving(documents));
    page->load();
    page->eval("var f = document.getElementById('f'); var g = document.getElementById('g');");
    CHECK(page->boolean("loads.f === 1 && f.contentWindow.which === 'first' && loads.g === 1"));

    // From inside the frame, against its own document's URL: the same window
    // until the script is done, then a new one behind the same WindowProxy.
    page->eval("var first = f.contentWindow, firstArray = first.Array;");
    CHECK_EQ(string_in(frame_realm_of(*page, "f"), "location.href = 'second.html'; String(which)"), "first");
    CHECK(page->boolean("f.contentWindow === first && first.Array === firstArray && loads.f === 1"));
    page->realm->run_pending();
    CHECK(page->boolean("f.contentWindow === first && first.Array !== firstArray && f.contentWindow.which === 'second' && loads.f === 2"));
    CHECK(page->boolean("f.contentDocument.URL === 'https://example.test/sub/second.html' && f.getAttribute('src') === '/sub/first.html'"));

    // From the page, against the page's URL.
    page->eval("var second = f.contentWindow, secondArray = second.Array; second.location.assign('third.html');");
    page->realm->run_pending();
    CHECK(page->boolean("f.contentWindow === second && second.Array !== secondArray && f.contentWindow.which === 'third' && loads.f === 3"));

    // A URL that does not parse throws, as the Location's realm's DOMException;
    // the page's own Location throws the same.
    CHECK(page->boolean("!URL.canParse('https://exa mple.test/') && (function () { try { f.contentWindow.location = 'https://exa mple.test/'; }"
                        " catch (e) { return e instanceof f.contentWindow.DOMException && e.name === 'SyntaxError' && e.code === 12; } return false; })()"));
    CHECK(page->boolean("(function () { try { location.href = 'https://exa mple.test/'; } catch (e) { return e instanceof DOMException && e.name === 'SyntaxError'; } return false; })()"));

    // The fragment alone: the URL at once, hashchange after, the same document.
    page->eval("var third = f.contentWindow, thirdArray = third.Array; third.location.hash = 'part'; var hashAtOnce = third.location.href; third.location.href = 'third.html#other';");
    CHECK_EQ(page->string("hashAtOnce"), "https://example.test/dir/third.html#part");
    page->realm->run_pending();
    CHECK(page->boolean("f.contentWindow === third && third.Array === thirdArray && loads.f === 3"));
    // One hashchange for each, both run after the script: each listener reads
    // the URL as it stands by then.
    CHECK_EQ(page->string("JSON.stringify(third.hashes)"), R"(["#other","#other"])");
    // The fragment the URL already has fires nothing, set as the hash or in
    // the whole URL.
    page->eval("third.location.hash = 'other'; third.location.hash = '#other'; third.location.href = 'third.html#other';");
    page->realm->run_pending();
    CHECK(page->boolean("f.contentWindow === third && third.Array === thirdArray && loads.f === 3"));
    CHECK_EQ(page->string("JSON.stringify(third.hashes)"), R"(["#other","#other"])");

    // A reload reopens the document at its URL.
    page->eval("third.location.reload();");
    page->realm->run_pending();
    CHECK(page->boolean("f.contentWindow === third && third.Array !== thirdArray && f.contentWindow.which === 'third' && loads.f === 4"));
    CHECK_EQ(page->string("f.contentWindow.location.href"), "https://example.test/dir/third.html#other");

    // replace from the page; the window's location setter from inside.
    page->eval("f.contentWindow.location.replace('/sub/first.html');");
    page->realm->run_pending();
    CHECK(page->boolean("f.contentWindow.which === 'first' && loads.f === 5"));
    string_in(frame_realm_of(*page, "f"), "window.location = 'second.html'; ''");
    page->realm->run_pending();
    CHECK(page->boolean("f.contentWindow.which === 'second' && loads.f === 6"));

    // Of two navigations asked in one script only the later happens: a
    // Location's and then a changed src; two changed srcdocs.
    page->eval("f.contentWindow.location.href = '/sub/second.html'; f.src = '/sub/third.html';");
    page->realm->run_pending();
    CHECK(page->boolean("f.contentWindow.which === 'third, against the frame' && loads.f === 7"));
    page->eval("g.srcdoc = \"<script>var which = 'g2';</script>\"; g.srcdoc = \"<script>var which = 'g3';</script>\";");
    page->realm->run_pending();
    CHECK(page->boolean("g.contentWindow.which === 'g3' && loads.g === 2"));

    // A frame its Location took elsewhere no longer shows what its attributes
    // name: setting src or srcdoc to the value it has brings that back.
    page->eval("f.contentWindow.location.href = '/sub/second.html'; g.contentWindow.location.href = '/sub/second.html';");
    page->realm->run_pending();
    CHECK(page->boolean("f.contentWindow.which === 'second' && loads.f === 8 && g.contentWindow.which === 'second' && loads.g === 3"));
    page->eval("f.setAttribute('src', f.getAttribute('src')); g.srcdoc = g.getAttribute('srcdoc');");
    page->realm->run_pending();
    CHECK_EQ(page->string("String(f.contentWindow.which)"), "third, against the frame");
    CHECK_EQ(page->string("String(g.contentWindow.which)"), "g3");
    CHECK(page->boolean("loads.f === 9 && loads.g === 4"));
    // A reload of an srcdoc document opens it anew, from the srcdoc.
    page->eval("var gShown = g.contentWindow, gArray = gShown.Array; gShown.location.reload();");
    page->realm->run_pending();
    CHECK(page->boolean("g.contentWindow === gShown && gShown.Array !== gArray && g.contentWindow.which === 'g3' && loads.g === 5"));
    // The same holds for a document made by a javascript: URL its Location
    // navigated to.
    page->eval("g.contentWindow.location.href = 'javascript:\"<p id=made>made</p>\"';");
    page->realm->run_pending();
    CHECK(page->boolean("g.contentDocument.getElementById('made') !== null && loads.g === 6"));
    page->eval("g.srcdoc = g.getAttribute('srcdoc');");
    page->realm->run_pending();
    CHECK(page->boolean("g.contentWindow.which === 'g3' && loads.g === 7"));
    CHECK(page->navigations.empty());
    CHECK_EQ(page->console, "");
    page.reset();

    // A page's own hash: a move to the fragment, which the page makes and
    // its host is told of (loading nothing), but not to the fragment the URL
    // already has.
    auto hashed = std::make_unique<Page>("<!DOCTYPE html>", "https://example.test/dir/page.html#here");
    hashed->load();
    hashed->eval("location.hash = 'here'; location.hash = '#here';");
    CHECK(hashed->fragment_navigations.empty());
    hashed->eval("location.hash = 'there';");
    CHECK_EQ(hashed->fragment_navigations.size(), 1u);
    CHECK(hashed->navigations.empty());
    CHECK_EQ(hashed->console, "");
    hashed.reset();
}

// Submitting a form (HTML §4.10.21): what is sent, where it goes and which
// of several submissions wins; and the form a control is of, by the tree or
// by the parser.
void test_form_submission()
{
    std::vector<std::string> posted;
    std::vector<std::string> fetched;
    bindings::HostHooks hooks = hooks_serving({});
    hooks.frame_document = [&](dom::Element const&, net::Url const& base, net::ContentSecurityPolicy*, std::vector<bindings::FrameAncestor> const&,
                               std::optional<net::Url> const& target) -> std::optional<bindings::FrameDocument> {
        bindings::FrameDocument answer;
        answer.url = target ? *target : *net::parse_url("about:blank");
        answer.origin = base;
        if (target)
            fetched.push_back(target->serialize());
        return answer;
    };
    hooks.posted_frame_document = [&](dom::Element const&, net::Url const& base, net::ContentSecurityPolicy*, std::vector<bindings::FrameAncestor> const&,
                                      net::Url const& target, net::PostedForm const& form) -> std::optional<bindings::FrameDocument> {
        posted.push_back(target.serialize() + " " + form.content_type + " " + form.origin + " " + std::string(form.body.begin(), form.body.end()));
        bindings::FrameDocument answer;
        answer.url = target;
        answer.origin = base;
        answer.content_type = "text/plain";
        answer.bytes.assign(form.body.begin(), form.body.end());
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<iframe name=one id=one></iframe><iframe name=two id=two></iframe>
<form id=f action="/go?old=1#part" target=one><input name=a value="1 &amp; 2"><input type=checkbox name=off><textarea name=t wrap=hard cols=20>x
y</textarea><input type=image id=pic name=at><button id=b name=b value=bv>Go</button><button id=c formaction="/other" formtarget=two formmethod=post>Post</button></form>
<table><form id=rows><tr><td><input name=cell value=kept><input type=radio name=r value=1 required><input type=radio name=r value=2 checked></td></tr></form></table>
<dialog id=d open><form method=dialog><button id=ok value=fine>OK</button></form></dialog>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    auto const settle = [&] {
        for (int i = 0; i < 4; ++i)
            page->realm->run_pending();
    };
    settle();

    // A GET: the data in place of the query, the button that sent it with it.
    page->eval("b.click()");
    CHECK(fetched.empty()); // in a task, not at once
    settle();
    CHECK(fetched == std::vector<std::string> { "https://example.test/go?a=1+%26+2&t=x%0D%0Ay&b=bv#part" });
    // A button's own address, method and target.
    page->eval("c.click()");
    settle();
    CHECK(posted == std::vector<std::string> { "https://example.test/other application/x-www-form-urlencoded https://example.test a=1+%26+2&t=x%0D%0Ay" });
    // What came back was no markup, and is shown as the text it is.
    CHECK_EQ(page->string("two.document.querySelector('pre').textContent"), "a=1+%26+2&t=x%0D%0Ay");

    // Plain text, and an image button's coordinates.
    posted.clear();
    page->eval("f.method = 'post'; f.enctype = 'text/plain'; f.requestSubmit(pic)");
    settle();
    CHECK(posted.size() == 1 && posted[0].ends_with("text/plain https://example.test a=1 & 2\r\nt=x\r\ny\r\nat.x=0\r\nat.y=0\r\n"));

    // The formdata event adds to what is sent; a canceled submit sends nothing.
    posted.clear();
    page->eval("f.enctype = ''; f.onformdata = function (e) { e.formData.set('a', 'said'); e.formData.append('more', 'yes'); };"
               " f.onsubmit = function (e) { window.by = e.submitter; return false; }; f.requestSubmit(b)");
    settle();
    CHECK(posted.empty() && page->boolean("by === b"));
    page->eval("f.submit(); f.onformdata = f.onsubmit = null;");
    settle();
    CHECK(posted.size() == 1 && posted[0].ends_with(" a=said&t=x%0D%0Ay&more=yes"));

    // Only the last of several submissions to one window goes; ones to
    // different windows all do; and a button's own takes the place of any.
    fetched.clear();
    page->eval("f.method = 'get'; f.t.remove(); f.a.value = 1; f.submit(); f.a.value = 2; f.submit(); f.target = 'two'; f.submit();");
    settle();
    CHECK(fetched == (std::vector<std::string> { "https://example.test/go?a=2#part", "https://example.test/go?a=2#part" }));
    fetched.clear();
    page->eval("f.target = 'one'; b.onclick = function () { f.submit(); f.target = 'two'; }; b.click(); b.onclick = null;");
    settle();
    CHECK(fetched == std::vector<std::string> { "https://example.test/go?a=2&b=bv#part" });
    // A script that sends the window elsewhere meanwhile has the last word.
    fetched.clear();
    page->eval("f.target = 'one'; f.submit(); one.document.location = '/elsewhere';");
    settle();
    CHECK(fetched == std::vector<std::string> { "https://example.test/elsewhere" });

    // The window of the page itself.
    page->eval("f.target = ''; f.submit();");
    settle();
    CHECK(page->navigations.size() == 1 && page->navigations[0].serialize() == "https://example.test/go?a=2#part");

    // method=dialog closes the dialog, with the button's value.
    page->eval("var closes = 0; d.onclose = function () { closes++; }; ok.click()");
    settle();
    CHECK(page->boolean("!d.open && d.returnValue === 'fine' && closes === 1"));

    // A form between a table's rows holds none of their fields and owns
    // them all the same, until one leaves the tree or names another form.
    CHECK(page->boolean("rows.children.length === 0 && rows.length === 3 && rows.cell.form === rows && rows[0] === rows.cell"));
    CHECK_EQ(page->string("[...new FormData(rows)].join(';')"), "cell,kept;r,2");
    CHECK(page->boolean("rows.r.length === 2 && rows.r.value === '2' && rows.r === rows.elements.r && rows.checkValidity()"));
    page->eval("var cell = rows.cell; cell.setAttribute('form', 'f'); var named = cell.form; cell.removeAttribute('form');");
    CHECK(page->boolean("named === f && cell.form === null && rows.length === 2"));
    page->eval("var radio = rows.r[0]; var cellOf = radio.parentNode; radio.remove(); cellOf.appendChild(radio);");
    CHECK(page->boolean("radio.form === null && rows.length === 1"));

    // A form's own properties: read, not written; and an old name still
    // reaches the field that had it.
    CHECK_EQ(page->string("f.a = 5; delete f[0]; f[0] = 5; try { Object.defineProperty(f, 'a', { value: 5 }); 'wrote' } catch (e) { e.name + (f.a === f[0]); }"), "TypeErrortrue");
    CHECK(page->boolean("var first = f.a; first.name = 'renamed'; f.a === first && f.renamed === first && Object.getOwnPropertyNames(f).includes('renamed')"));
    page->eval("first.name = 'a';");

    // Files a script gives a field are the field's: shown, checked and sent.
    CHECK_EQ(page->string("var up = document.createElement('input'); up.type = 'file'; up.name = 'up'; up.required = true; f.append(up);"
                          " var store = new DataTransfer(); store.items.add(new File(['hi'], 'note.txt', { type: 'text/plain' }));"
                          " var before = up.checkValidity(); up.files = store.files;"
                          " [before, up.checkValidity(), up.value, new FormData(f).get('up') === up.files[0]].join()"),
        "false,true,C:\\fakepath\\note.txt,true");
    page->eval("up.remove()");

    // What a click does is up to the type the listeners left the input.
    fetched.clear();
    page->eval("var late = document.createElement('input'); late.type = 'text'; late.name = 'late'; f.append(late); f.target = 'one';"
               " late.onclick = function () { late.type = 'submit'; late.value = 'now'; }; late.click();");
    settle();
    CHECK(fetched == std::vector<std::string> { "https://example.test/go?a=2&late=now#part" });
    page->eval("late.remove()");

    // Autofill's words, an address in ASCII, a label's focus, and a tree
    // outside the document.
    CHECK_EQ(page->string("f.a.autocomplete = ' Shipping  WORK email '; var one1 = f.a.autocomplete; f.a.autocomplete = 'nonsense'; one1 + '|' + f.a.autocomplete"), "shipping work email|");
    CHECK_EQ(page->string("var mail = document.createElement('input'); mail.type = 'email'; mail.value = 'a@b\u00fccher.example'; mail.value + mail.validity.valid"), "a@xn--bcher-kva.exampletrue");
    CHECK(page->boolean("var label = document.createElement('label'); label.innerHTML = '<input>'; f.append(label); label.focus();"
                        " document.activeElement === label.firstChild && (label.remove(), label.firstChild.labels.length === 1)"));
    CHECK_EQ(page->console, "");
    page.reset();
}

// Every iframe has a window from its insertion on (HTML §4.8.5): the initial
// about:blank document, of its parent's origin, which the document its src
// or srcdoc names replaces behind the same WindowProxy, with that document's
// load alone. A frame whose document cannot be shown keeps its window: an
// empty error document of a new opaque origin for one the host has no answer
// for, and a page around it, of its own origin, for one that is not markup.
void test_every_iframe_has_a_window()
{
    std::map<std::string, std::string> documents;
    documents["https://example.test/sub/doc.html"] = "<script>var which = 'doc';</script>";
    bindings::HostHooks hooks = hooks_serving(documents);
    auto const serving = hooks.frame_document;
    hooks.frame_document = [serving](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const& ancestors,
                               std::optional<net::Url> const& target) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const src = iframe.find_attribute("src");
        if (!target && src && src->value == "/sub/pic.png") {
            bindings::FrameDocument picture;
            picture.content_type = "image/png";
            picture.bytes = { 0x89, 'P', 'N', 'G' };
            picture.url = *net::parse_url("https://example.test/sub/pic.png");
            picture.origin = picture.url;
            return picture;
        }
        return serving(iframe, base, policy, ancestors, target);
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<script>var loads = {}; document.addEventListener('load', function (e) { if (e.target.tagName === 'IFRAME') loads[e.target.id] = (loads[e.target.id] || 0) + 1; }, true);</script>
<iframe id=doc src="/sub/doc.html"></iframe>
<script>var doc = document.getElementById('doc'); var docAtParse = doc.contentWindow;
var docBlank = docAtParse !== null && doc.contentDocument.URL === 'about:blank' && loads.doc === undefined;</script>
<iframe id=missing src="/sub/missing.html"></iframe>
<iframe id=pic src="/sub/pic.png"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    page->eval("var missing = document.getElementById('missing'); var pic = document.getElementById('pic');"
               " function reach(w) { try { return typeof w.document; } catch (e) { return e.name; } }");
    // During the parse, the initial about:blank; then the document named.
    CHECK(page->boolean("docBlank"));
    CHECK(page->boolean("doc.contentWindow === docAtParse && docAtParse.which === 'doc' && loads.doc === 1"));
    // No answer: a window of another origin, and the load.
    CHECK(page->boolean("missing.contentWindow !== null && missing.contentDocument === null && loads.missing === 1"));
    CHECK_EQ(page->string("reach(missing.contentWindow)"), "SecurityError");
    // Not markup: a page around the picture, at its address and of its type.
    CHECK(page->boolean("pic.contentDocument !== null && pic.contentDocument.URL === 'https://example.test/sub/pic.png' && pic.contentDocument.contentType === 'image/png'"
                        " && pic.contentDocument.body.childNodes.length === 1 && pic.contentDocument.images[0].src === pic.contentDocument.URL && loads.pic === 1"));

    // Script-inserted: the window at once, the document after the script.
    page->eval("var late = document.createElement('iframe'); late.id = 'late'; late.src = '/sub/doc.html'; document.body.appendChild(late);"
               " var lateAtOnce = late.contentWindow; var lateBlank = lateAtOnce !== null && late.contentDocument.URL === 'about:blank' && loads.late === undefined;"
               " var gone = document.createElement('iframe'); gone.id = 'gone'; gone.src = '/sub/gone.html'; document.body.appendChild(gone);"
               " var goneAtOnce = gone.contentWindow;");
    CHECK(page->boolean("lateBlank && goneAtOnce !== null"));
    page->realm->run_pending();
    CHECK(page->boolean("late.contentWindow === lateAtOnce && lateAtOnce.which === 'doc' && loads.late === 1"));
    CHECK(page->boolean("gone.contentWindow !== null && gone.contentWindow === goneAtOnce && gone.contentDocument === null && loads.gone === 1"));
    // A src emptied before the frame navigates names about:blank, which the
    // frame navigates to, with a load, though it shows an about:blank already.
    page->eval("var emptied = document.createElement('iframe'); emptied.id = 'emptied'; emptied.src = '/sub/doc.html'; document.body.appendChild(emptied);"
               " var emptiedAtOnce = emptied.contentWindow; emptied.src = '';");
    page->realm->run_pending();
    CHECK(page->boolean("emptiedAtOnce !== null && emptied.contentWindow === emptiedAtOnce && emptied.contentDocument.URL === 'about:blank' && loads.emptied === 1"));

    // A navigation by Location to what the host cannot answer keeps the
    // window; setting the src it has brings its document back.
    page->eval("docAtParse.location.href = '/sub/nowhere.html';");
    page->realm->run_pending();
    CHECK(page->boolean("doc.contentWindow === docAtParse && doc.contentDocument === null && loads.doc === 2"));
    CHECK_EQ(page->string("reach(docAtParse)"), "SecurityError");
    page->eval("doc.setAttribute('src', doc.getAttribute('src'));");
    page->realm->run_pending();
    CHECK(page->boolean("doc.contentWindow === docAtParse && docAtParse.which === 'doc' && loads.doc === 3"));
    CHECK_EQ(page->console, "");
    page.reset();
}

// A frame element is a navigable container as an iframe is (HTML §16.3.2):
// its window and initial about:blank document at insertion, then the document
// its src names; a window name taken from its name attribute at creation and
// not changed by the attribute after; no srcdoc. The parser gives one inside
// a frameset its initial document as it inserts it, so a frame that names
// nothing has loaded before DOMContentLoaded. Every check here answers false
// rather than throwing on an engine without frames.
void test_a_frame_has_a_window()
{
    std::map<std::string, std::string> documents;
    documents["https://example.test/sub/doc.html"] = "<script>var which = 'doc';</script>";
    auto page = std::make_unique<Page>("<!DOCTYPE html>", "https://example.test/dir/page.html", hooks_serving(documents));
    page->load();
    page->eval("var fr = document.createElement('frame'); fr.name = 'one'; fr.src = '/sub/doc.html'; document.body.appendChild(fr);"
               " var atOnce = fr.contentWindow; var blankAtOnce = atOnce != null && (fr.contentDocument || {}).URL === 'about:blank';");
    CHECK(page->boolean("blankAtOnce"));
    page->realm->run_pending();
    CHECK(page->boolean("atOnce != null && fr.contentWindow === atOnce && atOnce.which === 'doc' && atOnce.name === 'one'"
                        " && window.length === 1 && window[0] === atOnce && window.one === atOnce"));
    CHECK(page->boolean("typeof HTMLFrameElement === 'function' && fr instanceof HTMLFrameElement"
                        " && typeof HTMLFrameSetElement === 'function' && document.createElement('frameset') instanceof HTMLFrameSetElement"));
    // HTML's tabIndex getter answers 0 for a frame and an object as for an
    // iframe.
    CHECK(page->boolean("fr.tabIndex === 0 && document.createElement('object').tabIndex === 0"));
    // The name attribute names the navigable only as it is created.
    page->eval("fr.setAttribute('name', 'two');");
    CHECK_EQ(page->string("String(atOnce && atOnce.name)"), "one");
    // srcdoc is an iframe's alone: a frame with one shows about:blank.
    page->eval("var sd = document.createElement('frame'); sd.setAttribute('srcdoc', '<p id=x>'); document.body.appendChild(sd);");
    page->realm->run_pending();
    CHECK(page->boolean("sd.contentDocument != null && sd.contentDocument.URL === 'about:blank' && sd.contentDocument.getElementById('x') === null"));
    // So is sandbox: a frame with one runs its document's scripts, in its
    // parent's origin.
    page->eval("var sb = document.createElement('frame'); sb.setAttribute('sandbox', ''); sb.src = '/sub/doc.html'; document.body.appendChild(sb);");
    page->realm->run_pending();
    CHECK(page->boolean("sb.contentDocument != null && sb.contentWindow.which === 'doc'"));
    // A frame taken out of the tree takes its window with it.
    page->eval("var sbWindow = sb.contentWindow; sb.remove();");
    CHECK(page->boolean("sbWindow != null && sbWindow.closed === true && sb.contentWindow === null"));

    auto parsed = std::make_unique<Page>(
        R"HTML(<!DOCTYPE html><script>var log = [];</script><frameset><frame id=p src="/sub/doc.html" onload="log.push('p')"></frameset>)HTML",
        "https://example.test/dir/page.html", hooks_serving(documents));
    parsed->load();
    CHECK(parsed->boolean("(function () { var w = (document.getElementById('p') || {}).contentWindow;"
                          " return w != null && w.which === 'doc' && log.join() === 'p' && window.length === 1; })()"));
    // The order of loads: q, which names nothing, as the parser inserts it;
    // p, whose document is fetched, as the parse ends.
    auto ordered = std::make_unique<Page>(
        R"HTML(<!DOCTYPE html><script>var log = []; document.addEventListener('DOMContentLoaded', function () { log.push('dcl'); });</script>)HTML"
        R"HTML(<frameset><frame id=p src="/sub/doc.html" onload="log.push('p')"><frame id=q onload="log.push('q')"></frameset>)HTML",
        "https://example.test/dir/page.html", hooks_serving(documents));
    ordered->load();
    CHECK_EQ(ordered->string("log.join()"), "q,dcl,p");
    // A src written on a frame already in the tree navigates it to the
    // document the new URL names; the WindowProxy it had stays its own.
    documents["https://example.test/sub/other.html"] = "<script>var which = 'other';</script>";
    page->eval("fr.src = '/sub/other.html';");
    page->realm->run_pending();
    CHECK(page->boolean("atOnce != null && fr.contentWindow === atOnce && atOnce.which === 'other'"
                        " && (fr.contentDocument || {}).URL === 'https://example.test/sub/other.html'"));
    CHECK_EQ(page->console + parsed->console + ordered->console, "");
    ordered.reset();
    parsed.reset();
    page.reset();
}

// An object or an embed has no window at insertion. A task after it decides
// what the element represents (HTML §4.8.6 and §4.8.7): a window for a
// document the engine shows (markup, XML and SVG, text, JSON), named by the
// name attribute at that moment, with its load; an image for a picture, with
// a load; and otherwise the object's fallback or the embed's nothing. A
// document that cannot be had fires error at an object and load at an embed.
// The parse decides for the elements it inserted as it ends, in tree order,
// so that an object's fallback is settled before what is inside it: nothing
// inside an object that shows a document, a media element, or a subtree that
// is not rendered gets a window. Every check here answers false rather than
// throwing on an engine without them.
void test_objects_and_embeds_have_windows()
{
    std::map<std::string, std::string> documents;
    documents["https://example.test/sub/doc.html"] = "<script>var which = 'doc';</script>";
    documents["https://example.test/sub/two.html"] = "<script>var which = 'two';</script>";
    documents["https://example.test/sub/pic.svg"] = "<svg xmlns=\"http://www.w3.org/2000/svg\"/>";
    bindings::HostHooks hooks = hooks_serving(documents);
    auto const serving = hooks.frame_document;
    hooks.frame_document = [serving](dom::Element const& element, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const& ancestors,
                               std::optional<net::Url> const& target) -> std::optional<bindings::FrameDocument> {
        std::optional<bindings::FrameDocument> answer;
        if (target && target->serialize_path() == "/sub/pic.png") {
            answer = bindings::FrameDocument {};
            answer->content_type = "image/png";
            answer->bytes = { 0x89, 'P', 'N', 'G' };
            answer->url = *target;
            answer->origin = *target;
            return answer;
        }
        answer = serving(element, base, policy, ancestors, target);
        if (answer && target && target->serialize_path().ends_with(".svg"))
            answer->content_type = "image/svg+xml";
        return answer;
    };
    auto page = std::make_unique<Page>("<!DOCTYPE html>", "https://example.test/dir/page.html", hooks);
    page->load();
    page->eval("var ev = {}; function track(el, id) {"
               " el.onload = function () { ev[id + 'l'] = (ev[id + 'l'] || 0) + 1; };"
               " el.onerror = function () { ev[id + 'e'] = (ev[id + 'e'] || 0) + 1; }; }"
               " var o = document.createElement('object'); o.name = 'obj'; o.data = '/sub/doc.html'; track(o, 'o'); document.body.appendChild(o);"
               " var oAtOnce = o.contentWindow;"
               " var i = document.createElement('object'); i.data = '/sub/pic.png'; track(i, 'i'); document.body.appendChild(i);"
               " var f = document.createElement('object'); f.data = '/sub/missing.html'; track(f, 'f'); document.body.appendChild(f);"
               " var e = document.createElement('embed'); e.name = 'emb'; e.src = '/sub/doc.html'; track(e, 'e'); document.body.appendChild(e);"
               " var n = document.createElement('embed'); n.src = '/sub/missing.html'; track(n, 'n'); document.body.appendChild(n);"
               " var s = document.createElement('embed'); s.src = '/sub/pic.svg'; document.body.appendChild(s);");
    page->realm->run_pending();
    // A document: a window after the script, named as the element was then.
    CHECK(page->boolean("oAtOnce === null && o.contentWindow != null && o.contentWindow.which === 'doc' && o.contentWindow.name === 'obj' && ev.ol === 1 && !ev.oe"));
    CHECK(page->boolean("o.contentWindow != null && window.obj === o.contentWindow && o.contentWindow.frameElement === o"));
    // A picture: no window, a load.
    CHECK(page->boolean("i.contentWindow === null && ev.il === 1 && !ev.ie"));
    // Nothing to be had: an object's error, an embed's load.
    CHECK(page->boolean("f.contentWindow === null && ev.fe === 1 && !ev.fl"));
    CHECK(page->boolean("!!window.emb && window.emb.frameElement === e && window.emb.which === 'doc' && ev.el === 1"));
    CHECK(page->boolean("ev.nl === 1 && !ev.ne"));
    // SVG is a document too, which getSVGDocument answers for; a markup one
    // it does not.
    CHECK(page->boolean("window.length === 3 && typeof s.getSVGDocument === 'function' && s.getSVGDocument() !== null"
                        " && s.getSVGDocument().contentType === 'image/svg+xml' && o.getSVGDocument() === null"));
    // An iframe the page makes and inserts into the object's document has its
    // window there, though its getters are the page's.
    page->eval("var deep = document.createElement('iframe'); if (o.contentDocument) o.contentDocument.body.appendChild(deep);");
    CHECK(page->boolean("deep.contentWindow != null && deep.contentWindow.parent === o.contentWindow"));

    // Inside an object with nothing to show, an embed gets its window; inside
    // one that shows a document, none, and its name is the element's.
    auto nested = std::make_unique<Page>(R"HTML(<!DOCTYPE html><object><embed name=inner src="/sub/doc.html"></object>)HTML"
                                         R"HTML(<object data="/sub/doc.html"><embed name=hidden src="/sub/doc.html"></object>)HTML",
        "https://example.test/dir/page.html", hooks);
    nested->load();
    CHECK(nested->boolean("window.length === 2 && window.inner != null && window.inner.which === 'doc'"
                          " && window.hidden != null && window.hidden.tagName === 'EMBED'"));
    // Inside a media element: none.
    auto media = std::make_unique<Page>(R"HTML(<!DOCTYPE html><video><object data="/sub/doc.html"></object></video><object data="/sub/doc.html"></object>)HTML",
        "https://example.test/dir/page.html", hooks);
    media->load();
    CHECK(media->boolean("window.length === 1"));
    // Not rendered, under an ancestor with display: none: none, and no event;
    // a box of no size is rendered.
    css::ComputedStyle shown;
    shown.display = css::Display::Block;
    css::ComputedStyle gone = shown;
    gone.display = css::Display::None;
    bindings::HostHooks styled = hooks;
    styled.computed_style = [&shown, &gone](dom::Element const& element) -> css::ComputedStyle const* {
        dom::Attr const* const id = element.find_attribute("id");
        return id && id->value == "gone" ? &gone : &shown;
    };
    auto hidden = std::make_unique<Page>(R"HTML(<!DOCTYPE html><script>var ev = [];</script>)HTML"
                                         R"HTML(<div id=gone><object data="/sub/doc.html" onload="ev.push('h')" onerror="ev.push('he')"></object></div>)HTML"
                                         R"HTML(<embed id=z width=0 height=0 src="/sub/doc.html" onload="ev.push('z')">)HTML",
        "https://example.test/dir/page.html", std::move(styled));
    hidden->load();
    CHECK(hidden->boolean("window.length === 1 && window[0] != null && window[0].frameElement === document.getElementById('z') && ev.join() === 'z'"));
    // A parsed object whose data a script changes before the parse ends is
    // decided once, at the parse end, by what its data names then: one load,
    // the second document, and nothing left for the update the script queued.
    auto changed = std::make_unique<Page>(R"HTML(<!DOCTYPE html><script>var n = 0, e = 0;</script>)HTML"
                                          R"HTML(<object id=x data="/sub/doc.html" onload="n++" onerror="e++"></object>)HTML"
                                          R"HTML(<script>x.setAttribute('data', '/sub/two.html');</script>)HTML",
        "https://example.test/dir/page.html", hooks);
    changed->load();
    changed->realm->run_pending();
    CHECK(changed->boolean("n === 1 && e === 0 && x.contentWindow != null && x.contentWindow.which === 'two'"));
    // A blob: URL that URL.createObjectURL made names its Blob's document until
    // it is revoked (File API §8): each URL a new one, of the page's origin,
    // shown by an object and an embed alike; a revoked one names nothing, an
    // object's error; and only a Blob makes one.
    page->eval("var made = URL.createObjectURL(new Blob(['<script>var which = \"blob\";<\\/script>'], { type: 'text/html' }));"
               " var gone = URL.createObjectURL(new Blob(['<script>var which = \"gone\";<\\/script>'], { type: 'text/html' }));"
               " URL.revokeObjectURL(gone);"
               " var bo = document.createElement('object'); bo.data = made; track(bo, 'bo'); document.body.appendChild(bo);"
               " var go = document.createElement('object'); go.data = gone; track(go, 'go'); document.body.appendChild(go);"
               " var be = document.createElement('embed'); be.src = made; track(be, 'be'); document.body.appendChild(be);");
    page->realm->run_pending();
    CHECK(page->boolean("made !== gone && made.startsWith('blob:https://example.test/') && made.length === 'blob:https://example.test/'.length + 36"));
    CHECK(page->boolean("bo.contentWindow != null && bo.contentWindow.which === 'blob' && ev.bol === 1 && !ev.boe"));
    CHECK(page->boolean("ev.bel === 1 && window.length === 5 && window[4] != null && window[4].which === 'blob'"));
    CHECK(page->boolean("go.contentWindow === null && ev.goe === 1 && !ev.gol"));
    // A blob: URL goes when the document that made it unloads (File API §8,
    // HTML's unloading document cleanup steps): one a frame's document made
    // names nothing once the frame is removed.
    page->eval(R"JS(var maker = document.createElement('object');
        maker.data = URL.createObjectURL(new Blob(['<script>parent.fromFrame = URL.createObjectURL(new Blob(["<p>orphan</p>"], { type: "text/html" }));<\/script>'], { type: 'text/html' }));
        document.body.appendChild(maker);)JS");
    page->realm->run_pending();
    CHECK(page->boolean("typeof fromFrame === 'string' && fromFrame.startsWith('blob:https://example.test/')"));
    page->eval("maker.remove();");
    page->realm->run_pending();
    page->eval("var oo = document.createElement('object'); oo.data = fromFrame; track(oo, 'oo'); document.body.appendChild(oo);");
    page->realm->run_pending();
    CHECK(page->boolean("oo.contentWindow === null && ev.ooe === 1 && !ev.ool"));
    // A blob: URL's document nests no deeper than a fetched one: a document
    // that shows its own blob: URL again is refused once two of the documents
    // it would be inside have that URL, and one that makes a new URL each time
    // stops ten windows below the page. Each document stops itself at twenty.
    page->eval(R"JS(var deepest = { self: 0, fresh: 0 };
        var nester = function (kind) {
            return '<!DOCTYPE html><body><script>var d = 0, w = window; while (w !== w.parent && d < 30) { d++; w = w.parent; }'
                + ' w.deepest.' + kind + ' = Math.max(w.deepest.' + kind + ', d);'
                + ' if (d < 20) { var n = document.createElement("object");'
                + (kind === 'self' ? ' n.data = location.href;' : ' n.data = URL.createObjectURL(new Blob([w.nester("fresh")], { type: "text/html" }));')
                + ' document.body.appendChild(n); }</' + 'script></body>';
        };
        var ns = document.createElement('object'); ns.data = URL.createObjectURL(new Blob([nester('self')], { type: 'text/html' })); document.body.appendChild(ns);
        var nf = document.createElement('object'); nf.data = URL.createObjectURL(new Blob([nester('fresh')], { type: 'text/html' })); document.body.appendChild(nf);)JS");
    page->realm->run_pending();
    CHECK(page->boolean("deepest.self === 2"));
    CHECK(page->boolean("deepest.fresh === 10"));
    CHECK(page->boolean("(function () { try { URL.createObjectURL({}); return false; } catch (e) { return e instanceof TypeError; } })()"));
    // An object's useMap reflects its usemap attribute, which HTML's obsolete
    // features still give HTMLObjectElement.
    CHECK(page->boolean("o.useMap === '' && (o.setAttribute('usemap', '#m'), o.useMap === '#m')"
                        " && (o.useMap = '#n', o.getAttribute('usemap') === '#n')"));
    CHECK_EQ(page->console + nested->console + media->console + hidden->console + changed->console, "");
    changed.reset();
    hidden.reset();
    media.reset();
    nested.reset();
    page.reset();
}

// A page's own javascript: URLs: followed by a link or set on its Location,
// one runs in the page, in a task after the script, and leaves the page where
// it is; a string it comes to is the page's new text. The host is asked to go
// nowhere.
void test_javascript_urls_in_a_page()
{
    auto page = std::make_unique<Page>("<a id=empty href='javascript:'>x</a><a id=runs href='javascript:ran%20=%20(window.ran||0)+1;void(0)'>x</a><p id=kept>kept</p>",
        "https://example.test/page.html");
    page->load();
    page->eval("document.getElementById('empty').click(); document.getElementById('runs').click(); var atOnce = window.ran;");
    page->realm->run_pending();
    CHECK_EQ(page->string("atOnce + ' ' + ran + ' ' + !!document.getElementById('kept')"), "undefined 1 true");
    page->eval("location.href = 'javascript:ran = 5';");
    page->realm->run_pending();
    CHECK_EQ(page->string("ran + ' ' + !!document.getElementById('kept')"), "5 true");
    page->eval("location = \"javascript:'<b id=made>made</b>'\";");
    page->realm->run_pending();
    CHECK_EQ(page->string("!!document.getElementById('kept') + ' ' + document.getElementById('made').textContent + ' ' + location.href"), "false made https://example.test/page.html");
    CHECK_EQ(page->navigations.size(), std::size_t { 0 });
}

// javascript: URLs in frames (HTML §7.4.2.2, "navigate to a javascript: URL").
// An iframe whose src is one gets the initial about:blank document at once;
// the script runs in that document's realm, after the script that inserted
// the iframe, or before the page's load for one the parser inserted. A string
// result replaces the frame's document with one parsed from it, at the old
// document's URL, with a load event; anything else leaves the document, with
// the load event of the initial insertion only. A frame navigated to one by its
// Location, or by a changed src, is treated the same, even when a script
// changes a parser-inserted iframe's src to one before the page is parsed.
// Only script of the origin of the frame's document runs one there: not the
// page's in a frame sandboxed into an opaque origin, nor in a frame of
// another origin.
void test_javascript_urls_in_frames()
{
    std::map<std::string, std::string> documents;
    documents["https://example.test/sub/first.html"] = "<script>var which = 'first';</script>";
    documents["https://other.test/doc.html"] = "<script>var which = 'other';</script>";
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<script>var loads = {}; document.addEventListener('load', function (e) { if (e.target.tagName === 'IFRAME') loads[e.target.id] = (loads[e.target.id] || 0) + 1; }, true);</script>
<iframe id=p src="javascript:'<p id=parsed>parsed</p>'"></iframe>
<iframe id=n src="javascript:parent.parsedRan = (parent.parsedRan || 0) + 1"></iframe>
<iframe id=late src="/sub/first.html"></iframe>
<script>document.getElementById('late').src = "javascript:'<b id=js>js</b>'";</script>
<iframe id=boxed sandbox=allow-scripts src="javascript:'<p id=replaced>replaced</p>'"></iframe>
<iframe id=other src="https://other.test/doc.html"></iframe>
<script>var pageLoadSaw = null; onload = function () { pageLoadSaw = [loads.p, loads.n].join(); };</script>)HTML",
        "https://example.test/dir/page.html", hooks_serving(documents));
    page->load();
    page->eval("var p = document.getElementById('p'); var n = document.getElementById('n');");
    CHECK(page->boolean("pageLoadSaw === '1,1' && parsedRan === 1"));
    CHECK(page->boolean("(function (late) { return late.contentDocument !== null && late.contentDocument.getElementById('js') !== null && loads.late === 1; })(document.getElementById('late'))"));
    // The page's origin is not the opaque one of the sandboxed frame's
    // document, nor the other frame's: neither runs the page's URL.
    CHECK_EQ(string_in(frame_realm_of(*page, "boxed"), "document.getElementById('replaced') === null ? 'kept' : 'replaced'"), "kept");
    page->eval("document.getElementById('other').src = \"javascript:'<p id=replaced>replaced</p>'\";");
    page->realm->run_pending();
    CHECK_EQ(string_in(frame_realm_of(*page, "other"), "String(window.which) + (document.getElementById('replaced') === null ? ' kept' : ' replaced')"), "other kept");
    CHECK(page->boolean("p.contentDocument.getElementById('parsed').textContent === 'parsed' && p.contentDocument.URL === 'about:blank'"));
    CHECK(page->boolean("n.contentDocument.URL === 'about:blank' && n.contentDocument.body.childNodes.length === 0"));

    // Script-inserted: about:blank at once, the script after, in the frame.
    page->eval(R"JS(var s = document.createElement('iframe'); s.id = 's'; s.src = 'javascript:"<b id=made>" + (window !== parent) + "</b>"';
document.body.appendChild(s); var sBlank = s.contentWindow;
var atOnce = sBlank !== null && s.contentDocument.URL === 'about:blank' && loads.s === undefined;
var u = document.createElement('iframe'); u.id = 'u'; u.src = 'javascript:parent.insertedRan = true; 1'; document.body.appendChild(u);)JS");
    CHECK(page->boolean("atOnce"));
    page->realm->run_pending();
    CHECK(page->boolean("s.contentWindow === sBlank && s.contentDocument.getElementById('made').textContent === 'true' && s.contentDocument.URL === 'about:blank' && loads.s === 1"));
    CHECK(page->boolean("insertedRan === true && loads.u === 1 && u.contentDocument.body.childNodes.length === 0"));

    // Navigated to one: a string replaces the document; a number does not,
    // and fires no load; nor does a changed src to one.
    page->eval(R"JS(var sMade = s.contentWindow, madeArray = sMade.Array; sMade.location.href = 'javascript:"<i id=again>again</i>"'; var sameAfterScript = s.contentWindow === sMade && sMade.Array === madeArray;)JS");
    CHECK(page->boolean("sameAfterScript"));
    page->realm->run_pending();
    CHECK(page->boolean("s.contentWindow === sMade && sMade.Array !== madeArray && s.contentDocument.getElementById('again') !== null && loads.s === 2"));
    page->eval(R"JS(var sAgain = s.contentWindow, againArray = sAgain.Array; sAgain.location.href = 'javascript:parent.laterRan = true; 7'; u.src = 'javascript:parent.srcRan = (parent.srcRan || 0) + 1; 2';)JS");
    page->realm->run_pending();
    CHECK(page->boolean("laterRan === true && s.contentWindow === sAgain && sAgain.Array === againArray && s.contentDocument.getElementById('again') !== null && loads.s === 2"));
    CHECK(page->boolean("srcRan === 1 && loads.u === 1"));
    CHECK_EQ(page->console, "");
    page.reset();
}

// A frame's first navigation away from its initial about:blank document, to
// a document same origin-domain with it, keeps the window (HTML §7.5.1,
// create and initialize a Document object): its expandos, its listeners and
// its intrinsics go on under the new document. The about:blank document stays
// alive, with no window; its timers are cleared as it unloads. A later
// navigation, or one to another origin or domain, makes a new window.
// The document a reused window comes to is given what a window gives its
// document: a transition begun in it wants frames, without a script ever
// asking after its animations.
void test_a_reused_frame_windows_document_animates()
{
    std::map<std::string, std::string> documents;
    documents["https://example.test/sub/moves.html"]
        = "<style>#b { opacity: 1; transition: opacity 200ms linear } #b.dim { opacity: 0.4 }</style><p id=b class=dim>x</p>"
          "<script>getComputedStyle(document.getElementById('b')).opacity;"
          " setTimeout(function () { var b = document.getElementById('b'); b.className = ''; window.atStart = getComputedStyle(b).opacity; }, 100);</script>";
    auto page = std::make_unique<Page>("<!DOCTYPE html><p>page</p>", "https://example.test/dir/page.html", hooks_serving(documents));
    page->load();
    page->eval("var a = document.createElement('iframe'); a.id = 'a'; a.src = '/sub/moves.html'; document.body.appendChild(a); var aWindow = a.contentWindow;");
    page->realm->run_pending();
    CHECK(page->boolean("a.contentWindow === aWindow && a.contentDocument.getElementById('b') !== null"));
    page->clock = 2000;
    page->realm->run_pending();
    // The class is gone and the transition has begun: a frame is wanted for
    // it, with no timer left to wake anything.
    CHECK(page->boolean("aWindow.atStart !== undefined"));
    CHECK(page->realm->next_timer_due().has_value());
    page.reset();
}

void test_a_frame_reuses_the_initial_about_blank_window()
{
    std::map<std::string, std::string> documents;
    documents["https://example.test/sub/same.html"] = "<script>var sawPersisted = window.persisted; addEventListener('load', function () { window.didLoadFrame = true; });</script>";
    documents["https://www.example.test/sub/same.html"] = "<script>var sawPersisted = window.persisted;</script>";
    documents["https://other.test/doc.html"] = "<script>var which = 'other';</script>";
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<script>var loads = {}; document.addEventListener('load', function (e) { if (e.target.tagName === 'IFRAME') loads[e.target.id] = (loads[e.target.id] || 0) + 1; }, true);</script>)HTML",
        "https://example.test/dir/page.html", hooks_serving(documents));
    page->load();

    // A src named at the insertion: the navigation the initial about:blank
    // document stood in for keeps its window.
    page->eval("var a = document.createElement('iframe'); a.id = 'a'; a.src = '/sub/same.html'; document.body.appendChild(a);"
               " var aWindow = a.contentWindow, aBlankDoc = a.contentDocument, aArray = aWindow.Array;"
               " aWindow.persisted = 'kept'; aWindow.pinged = 0; aWindow.addEventListener('ping', function () { aWindow.pinged++; });"
               " aWindow.setTimeout(function () { aWindow.blankTimerRan = true; }, 5);");
    CHECK_EQ(string_in(frame_realm_of(*page, "a"), "location.hash = 'x'; history.replaceState('s', ''); addEventListener('hashchange', function () { window.sawHashchange = true; });"
        " var inner = document.createElement('iframe'); document.body.appendChild(inner); window.innerWindow = inner.contentWindow; String(innerWindow !== null && history.state === 's')"),
        "true");
    // Past the timer's due time: only the navigation's unload keeps it from
    // running.
    page->clock = 2000;
    page->realm->run_pending();
    CHECK(page->boolean("a.contentWindow === aWindow && aWindow.persisted === 'kept' && aWindow.sawPersisted === 'kept' && aWindow.Array === aArray && aWindow.didLoadFrame === true && loads.a === 1"));
    CHECK(page->boolean("aWindow.dispatchEvent(new aWindow.Event('ping')) && aWindow.pinged === 1"));
    CHECK(page->boolean("(function () { try { return a.contentDocument !== aBlankDoc && aBlankDoc.defaultView === null && a.contentDocument.defaultView === aWindow"
                        " && aBlankDoc.createElement('p').ownerDocument === aBlankDoc; } catch (e) { return false; } })()"));
    CHECK(page->boolean("aWindow.blankTimerRan === undefined"));
    CHECK(page->boolean("aWindow.history.state === null"));
    CHECK(page->boolean("aWindow.sawHashchange === undefined"));
    CHECK(page->boolean("aWindow.innerWindow.closed === true"));

    // A src set after the insertion's load: still the initial about:blank
    // document, still its window. An iframe put into that document now has
    // no browsing context to be a frame of.
    page->eval("var b = document.createElement('iframe'); b.id = 'b'; document.body.appendChild(b);"
               " var bWindow = b.contentWindow, bBlankDoc = b.contentDocument; bWindow.persisted = 'b'; b.src = '/sub/same.html';");
    page->realm->run_pending();
    CHECK(page->boolean("b.contentWindow === bWindow && bWindow.persisted === 'b' && loads.b === 2"));
    CHECK_EQ(string_in(frame_realm_of(*page, "b"), "(function () { try { var d = parent.bBlankDoc, i = d.createElement('iframe'); d.body.appendChild(i);"
                                                   " return String(i.contentWindow === null); } catch (e) { return e.name; } })()"),
        "true");

    // A javascript: URL's string result is a navigation too; the document it
    // makes is not the initial about:blank one, so the next navigation makes
    // a new window.
    page->eval("var c = document.createElement('iframe'); c.id = 'c'; document.body.appendChild(c);"
               " var cWindow = c.contentWindow; cWindow.persisted = 'c'; cWindow.location.href = 'javascript:\"<p id=made>made</p>\"';");
    page->realm->run_pending();
    CHECK(page->boolean("c.contentDocument.getElementById('made') !== null && cWindow.persisted === 'c' && loads.c === 2"));
    page->eval("cWindow.second = 2; cWindow.location.href = '/sub/same.html';");
    page->realm->run_pending();
    CHECK(page->boolean("c.contentWindow === cWindow && cWindow.second === undefined && cWindow.didLoadFrame === true"));

    // Another origin: a new window.
    page->eval("var d = document.createElement('iframe'); d.id = 'd'; d.src = 'https://other.test/doc.html'; document.body.appendChild(d); d.contentWindow.persisted = 'd';");
    page->realm->run_pending();
    CHECK_EQ(string_in(frame_realm_of(*page, "d"), "String(window.persisted)"), "undefined");

    // The same origin, but the page set document.domain, which the initial
    // about:blank document shares and the fetched one does not: a new window.
    // An srcdoc document has the page's origin itself, domain and all, so it
    // keeps the window, and goes on sharing the page's domain.
    auto domained = std::make_unique<Page>("<!DOCTYPE html>", "https://www.example.test/dir/page.html", hooks_serving(documents));
    domained->load();
    domained->clock = 2000;
    domained->eval("var e = document.createElement('iframe'); e.id = 'e'; document.body.appendChild(e); e.contentWindow.persisted = 'e';"
                   " document.domain = document.domain; e.src = '/sub/same.html';");
    domained->realm->run_pending();
    CHECK_EQ(string_in(frame_realm_of(*domained, "e"), "String(window.persisted)"), "undefined");
    domained->eval("var e2 = document.createElement('iframe'); e2.id = 'e2'; document.body.appendChild(e2); e2.contentWindow.persisted = 'e2'; e2.srcdoc = '<p id=x>x</p>';");
    domained->realm->run_pending();
    CHECK(domained->boolean("e2.contentWindow.persisted === 'e2' && e2.contentDocument.getElementById('x') !== null"));
    domained->eval("document.domain = 'example.test';");
    CHECK(domained->boolean("e2.contentDocument !== null && e2.contentDocument.domain === 'example.test'"));
    CHECK_EQ(page->console, "");
    CHECK_EQ(domained->console, "");
    domained.reset();
    page.reset();
}

// The iframe's sandbox attribute (HTML §7.6.2), its tokens ASCII
// case-insensitive, read when the frame navigates rather than when the
// attribute changes. Without allow-scripts no script runs in the frame, a
// javascript: URL's included, nor in a frame inside it whatever that frame's
// own sandbox says; without allow-same-origin its document's origin is opaque
// — window.origin "null", localStorage and document.cookie refused with a
// SecurityError, frameElement and the page's contentDocument null, its
// requests made as the opaque origin's, without credentials — while the page
// and the frame still reach each other's window, as postMessage needs;
// without allow-top-navigation it may not navigate the top, though it may
// reload it; and sandboxed at all it may navigate itself and its own frames
// but not a sibling.
void test_the_sandbox_attribute()
{
    std::map<std::string, std::string> documents;
    documents["https://example.test/sub/first.html"] = "<script>var which = 'first';</script>";
    documents["https://example.test/sub/fetch-opaque.html"] = "<script>var x = new XMLHttpRequest(); x.open('GET', 'opaque.txt'); x.send();</script>";
    documents["https://example.test/sub/fetch-same.html"] = "<script>var x = new XMLHttpRequest(); x.open('GET', 'same.txt'); x.send();</script>";
    std::string const probe = "<body><script>var r = [origin]; try { localStorage.length; r.push('storage'); } catch (e) { r.push(e.name); }"
                              " try { document.cookie; r.push('cookie'); } catch (e) { r.push(e.name); } r.push(parent === window ? 'self' : 'parent', frameElement ? 'element' : 'none');"
                              " document.body.setAttribute('data-probe', r.join(' ')); parent.postMessage(origin, '*');</script>";
    std::string const markup = R"HTML(<!DOCTYPE html>
<script>var messages = []; addEventListener('message', function (e) { messages.push(e.data + ' ' + e.origin + ' ' + (e.source === document.getElementById(e.origin === 'null' ? 'opaque' : 'same').contentWindow)); });</script>
<iframe id=none sandbox srcdoc="<script>parent.noneRan = true;</script>"></iframe>
<iframe id=noscripts sandbox="allow-same-origin" srcdoc="<script>parent.noScriptsRan = true;</script>"></iframe>
<iframe id=jsurl sandbox="allow-same-origin" src="javascript:parent.jsUrlRan = true; 1"></iframe>
<iframe id=opaque sandbox="allow-scripts" srcdoc="PROBE"></iframe>
<iframe id=same sandbox="allow-scripts allow-same-origin" srcdoc="PROBE"></iframe>
<iframe id=upper sandbox=" ALLOW-SCRIPTS	Allow-Same-Origin " srcdoc="<script>parent.upperRan = true;</script>"></iframe>
<iframe id=long sandbox="allow-ſcripts allow-same-origin" srcdoc="<script>parent.longRan = true;</script>"></iframe>
<iframe id=top1 sandbox="allow-scripts allow-same-origin" srcdoc="<script>try { top.location.href = 'elsewhere.html'; parent.topResult = 'navigated'; } catch (e) { parent.topResult = e.name; }</script>"></iframe>
<iframe id=top2 sandbox="allow-scripts allow-same-origin allow-top-navigation" srcdoc="<script>top.location.href = 'allowed.html'; parent.topAllowed = true;</script>"></iframe>
<iframe id=reload sandbox="allow-scripts allow-same-origin" srcdoc="<script>try { top.location.reload(); parent.reloadResult = 'reloaded'; } catch (e) { parent.reloadResult = e.name; }</script>"></iframe>
<iframe id=sib srcdoc="<script>var which = 'sibling';</script>"></iframe>
<iframe id=nav sandbox="allow-scripts allow-same-origin" srcdoc="<script>function tryToNavigate(target) { try { target.location.href = '/sub/first.html'; return 'navigated'; } catch (e) { return e.name; } }</script><iframe id=kid srcdoc='<script>var which = 1</script>'></iframe>"></iframe>
<iframe id=outer sandbox="allow-same-origin" srcdoc="<iframe srcdoc='<script>document.title = 1</script>'></iframe><iframe sandbox='allow-scripts allow-same-origin' srcdoc='<script>document.title = 1</script>'></iframe>"></iframe>
<iframe id=open srcdoc="<iframe srcdoc='<script>document.title = 1</script>'></iframe>"></iframe>
<iframe id=fetchOpaque sandbox="allow-scripts" src="/sub/fetch-opaque.html"></iframe>
<iframe id=fetchSame sandbox="allow-scripts allow-same-origin" src="/sub/fetch-same.html"></iframe>
<iframe id=fetchSrcdoc srcdoc="<script>var x = new XMLHttpRequest(); x.open('GET', 'https://example.test/sub/srcdoc.txt'); x.send();</script>"></iframe>)HTML";
    std::string html;
    for (std::size_t at = 0; at < markup.size();) {
        std::size_t const found = markup.find("PROBE", at);
        html += markup.substr(at, found == std::string::npos ? std::string::npos : found - at);
        if (found == std::string::npos)
            break;
        html += probe;
        at = found + 5;
    }
    auto page = std::make_unique<Page>(html, "https://example.test/dir/page.html", hooks_serving(documents));
    for (std::string const name : { "opaque", "same", "srcdoc", "named" }) {
        net::FetchResponse response;
        response.status = 200;
        response.status_text = "OK";
        response.body.assign(name.begin(), name.end());
        // The opaque origin's request is a CORS one, which this lets through.
        if (name == "opaque")
            response.headers.push_back(net::Header { "Access-Control-Allow-Origin", "*" });
        // Allowed to the page's origin alone, which an opaque origin is not.
        if (name == "named")
            response.headers.push_back(net::Header { "Access-Control-Allow-Origin", "https://example.test" });
        page->responses["https://example.test/sub/" + name + ".txt"] = response;
    }
    page->load();
    page->realm->run_pending();
    // No script at all without allow-scripts.
    bindings::Realm* const none = frame_realm_of(*page, "none");
    CHECK(none != nullptr && none->stats().scripts_run == 0 && none->stats().scripts_refused == 1);
    CHECK(page->boolean("typeof noScriptsRan === 'undefined' && typeof jsUrlRan === 'undefined'"));
    // An opaque origin without allow-same-origin, the page's with it; either
    // way the frame reaches its parent, and the page the frame's window, but
    // only a document of its own origin.
    CHECK_EQ(string_in(frame_realm_of(*page, "opaque"), "document.body.getAttribute('data-probe')"), "null SecurityError SecurityError parent none");
    CHECK_EQ(string_in(frame_realm_of(*page, "same"), "document.body.getAttribute('data-probe')"), "https://example.test storage cookie parent element");
    CHECK(page->boolean("document.getElementById('opaque').contentWindow !== null && document.getElementById('opaque').contentDocument === null"));
    CHECK(page->boolean("document.getElementById('same').contentWindow !== null && document.getElementById('same').contentDocument !== null"));
    CHECK_EQ(page->string("messages.join()"), "null null true,https://example.test https://example.test true");
    // No script inside a frame without allow-scripts, whatever its own sandbox
    // attribute says; a frame inside an unsandboxed one runs its script.
    CHECK_EQ(page->string("JSON.stringify(Array.from(document.getElementById('outer').contentDocument.querySelectorAll('iframe'), function (i) { return i.contentDocument.title; })"
                          ".concat(document.getElementById('open').contentDocument.querySelector('iframe').contentDocument.title))"),
        R"(["","","1"])");
    // Requests as the opaque origin: no credentials, and Origin: null; with
    // the page's origin, or an srcdoc document's inherited one, credentials.
    auto const requested = [&page](std::string const& line) { return std::find(page->requests.begin(), page->requests.end(), line) != page->requests.end(); };
    CHECK(requested("GET https://example.test/sub/opaque.txt (no credentials)"));
    CHECK(requested("GET https://example.test/sub/same.txt"));
    CHECK(requested("GET https://example.test/sub/srcdoc.txt"));
    page->request_headers.clear();
    string_in(frame_realm_of(*page, "fetchOpaque"), "var y = new XMLHttpRequest(); y.open('GET', 'opaque.txt'); y.send(); ''");
    page->realm->run_pending();
    CHECK(std::find(page->request_headers.begin(), page->request_headers.end(), "Origin: null") != page->request_headers.end());
    // A response allowed to the page's origin alone is refused to the opaque one.
    string_in(frame_realm_of(*page, "fetchOpaque"), "var named = 'waiting'; var z = new XMLHttpRequest(); z.onload = function () { named = 'loaded'; };"
                                                    " z.onerror = function () { named = 'refused'; }; z.open('GET', 'named.txt'); z.send(); ''");
    page->realm->run_pending();
    CHECK_EQ(string_in(frame_realm_of(*page, "fetchOpaque"), "named"), "refused");
    CHECK_EQ(page->console, "warn:XMLHttpRequest https://example.test/sub/named.txt: the CORS check on https://example.test/sub/named.txt failed|");
    page->console.clear();
    // Tokens compare ASCII case-insensitively, and only so.
    CHECK(page->boolean("upperRan === true && typeof longRan === 'undefined'"));
    // The top, only with allow-top-navigation; a reload of it asks no sandbox.
    CHECK(page->boolean("topResult === 'SecurityError' && topAllowed === true"));
    CHECK_EQ(page->string("String(reloadResult)"), "reloaded");
    std::string navigated;
    for (net::Url const& url : page->navigations)
        navigated += url.serialize() + " ";
    CHECK_EQ(navigated, "https://example.test/dir/allowed.html https://example.test/dir/page.html ");
    // Its own frames, not a sibling.
    page->eval("var nav = document.getElementById('nav'); var sib = document.getElementById('sib'); var kid = nav.contentDocument.getElementById('kid');"
               " var toSibling = nav.contentWindow.tryToNavigate(sib.contentWindow); var toChild = nav.contentWindow.tryToNavigate(kid.contentWindow);");
    CHECK(page->boolean("toSibling === 'SecurityError' && toChild === 'navigated' && kid.contentWindow.which === 1"));
    page->realm->run_pending();
    CHECK(page->boolean("sib.contentWindow.which === 'sibling' && kid.contentWindow.which === 'first'"));
    // Itself.
    page->eval("var toItself = nav.contentWindow.tryToNavigate(nav.contentWindow);");
    CHECK(page->boolean("toItself === 'navigated'"));
    page->realm->run_pending();
    CHECK(page->boolean("nav.contentWindow.which === 'first'"));
    // A changed attribute waits for the next navigation.
    page->eval("var same = document.getElementById('same'); var sameWindow = same.contentWindow; same.sandbox = 'allow-scripts';");
    page->realm->run_pending();
    CHECK(page->boolean("same.contentWindow === sameWindow && sameWindow.origin === 'https://example.test'"));
    page->eval("same.srcdoc = same.getAttribute('srcdoc') + ' ';");
    page->realm->run_pending();
    CHECK(page->boolean("same.contentWindow === sameWindow && same.contentDocument === null"));
    CHECK_EQ(string_in(frame_realm_of(*page, "same"), "document.body.getAttribute('data-probe')"), "null SecurityError SecurityError parent none");
    // A frame sandboxed into an opaque origin reaches its parent and the top
    // as windows of another origin, whatever origin its URL has.
    CHECK_EQ(string_in(frame_realm_of(*page, "opaque"), "(function () { try { return typeof parent.document; } catch (e) { return e.name; } })()"), "SecurityError");
    CHECK_EQ(string_in(frame_realm_of(*page, "opaque"), "top === parent ? 'top' : 'self'"), "top");
    // Nor may the page run a javascript: URL in it through its Location.
    page->eval("document.getElementById('opaque').contentWindow.location.href = \"javascript:'<p id=injected>injected</p>'\";");
    page->realm->run_pending();
    CHECK_EQ(string_in(frame_realm_of(*page, "opaque"), "document.getElementById('injected') === null ? 'kept' : 'injected'"), "kept");
    // A sandboxed frame may not navigate a parent that is not the top.
    page->eval(R"JS(var nested = sib.contentDocument.createElement('iframe'); nested.setAttribute('sandbox', 'allow-scripts allow-same-origin');
nested.srcdoc = "<script>try { parent.location.href = '/sub/first.html'; parent.ancestorResult = 'navigated'; } catch (e) { parent.ancestorResult = e.name; }</script>";
sib.contentDocument.body.appendChild(nested);)JS");
    page->realm->run_pending();
    CHECK(page->boolean("sib.contentWindow.ancestorResult === 'SecurityError' && sib.contentWindow.which === 'sibling'"));
    CHECK_EQ(page->console, "");
    page.reset();

    // A sandboxed document may not set document.domain, even with its page's
    // origin; the same document unsandboxed may.
    auto domains = std::make_unique<Page>("<!DOCTYPE html><iframe id=boxed sandbox='allow-scripts allow-same-origin' src=/sub/first.html></iframe>"
                                          "<iframe id=open src=/sub/first.html></iframe>",
        "https://example.test/dir/page.html", hooks_serving(documents));
    domains->load();
    domains->realm->run_pending();
    std::string const set_domain = "(function () { try { document.domain = document.domain; return 'set ' + document.domain; } catch (e) { return e.name + ' ' + document.domain; } })()";
    CHECK_EQ(string_in(frame_realm_of(*domains, "boxed"), set_domain), "SecurityError example.test");
    CHECK_EQ(string_in(frame_realm_of(*domains, "open"), set_domain), "set example.test");
    CHECK_EQ(domains->console, "");
    domains.reset();

    // Under a file: page, whose URLs all serialize their origin as "null", a
    // sandbox's opaque origin is still of no URL.
    std::map<std::string, std::string> files;
    files["file:///sub/fetch-opaque.html"] = documents["https://example.test/sub/fetch-opaque.html"];
    auto local = std::make_unique<Page>("<!DOCTYPE html><iframe sandbox=allow-scripts src=/sub/fetch-opaque.html></iframe>", "file:///dir/page.html", hooks_serving(files));
    net::FetchResponse open_response;
    open_response.status = 200;
    open_response.status_text = "OK";
    open_response.headers.push_back(net::Header { "Access-Control-Allow-Origin", "*" });
    local->responses["file:///sub/opaque.txt"] = open_response;
    local->load();
    local->realm->run_pending();
    CHECK(std::find(local->requests.begin(), local->requests.end(), "GET file:///sub/opaque.txt (no credentials)") != local->requests.end());
    CHECK_EQ(local->console, "");
    local.reset();
}

// structuredClone (HTML §2.7): a value serialized into a record of its own
// and made again — the language's values, the wrappers of its primitives,
// dates, regular expressions, buffers and every view over them, the keyed
// collections in order, errors by their native type, arrays with holes and
// extra properties, objects by their own enumerable keys, blobs and files —
// with identity and cycles kept inside one clone; what cannot be cloned is a
// DataCloneError at the call, and a transferred buffer is detached.
void test_structured_clone_values()
{
    auto page = loaded("<!DOCTYPE html><p>clone</p>");
    CHECK(page->boolean("(function () { var c = structuredClone([-0, NaN, 12n, undefined, '\\uD800']);"
                        " return Object.is(c[0], -0) && Number.isNaN(c[1]) && c[2] === 12n && c.length === 5 && 3 in c && c[4] === '\\uD800'; })()"));
    CHECK(page->boolean("(function () { var c = structuredClone([new Boolean(false), new Number(-0), new String('x'), Object(5n)]);"
                        " return c[0] instanceof Boolean && c[0].valueOf() === false && Object.is(c[1].valueOf(), -0)"
                        " && c[2] instanceof String && c[2].valueOf() === 'x' && typeof c[3] === 'object' && c[3].valueOf() === 5n; })()"));
    CHECK(page->boolean("(function () { var r = /a+/gi; r.lastIndex = 3; var c = structuredClone({ when: new Date(86400000), re: r });"
                        " return c.when instanceof Date && c.when.getTime() === 86400000 && c.re instanceof RegExp && c.re !== r"
                        " && c.re.source === 'a+' && c.re.flags === 'gi' && c.re.lastIndex === 0; })()"));
    CHECK(page->boolean("(function () { var buffer = new ArrayBuffer(8, { maxByteLength: 16 }); var bytes = new Uint8Array(buffer); bytes[1] = 7;"
                        " var c = structuredClone({ bytes: bytes, view: new DataView(buffer, 2), floats: new Float64Array([1.5]) });"
                        " return c.bytes instanceof Uint8Array && c.bytes[1] === 7 && c.bytes.buffer === c.view.buffer && c.bytes.buffer !== buffer"
                        " && c.bytes.buffer.maxByteLength === 16 && c.view instanceof DataView && c.view.byteOffset === 2 && c.floats[0] === 1.5; })()"));
    CHECK(page->boolean("(function () { var c = structuredClone(new Map([[{ k: 1 }, 'a'], ['b', new Set([3, 2, 1])]]));"
                        " return c instanceof Map && JSON.stringify(Array.from(c.keys())) === '[{\"k\":1},\"b\"]'"
                        " && c.get('b') instanceof Set && Array.from(c.get('b')).join() === '3,2,1'; })()"));
    CHECK(page->boolean("(function () { var e = new RangeError('bad', { cause: 'why' }); e.extra = 1; var c = structuredClone(e);"
                        " return c instanceof RangeError && c.message === 'bad' && c.cause === 'why' && !('extra' in c)"
                        " && !Object.prototype.hasOwnProperty.call(structuredClone(new TypeError()), 'message'); })()"));
    // A DOMException clones with its name, message and stack. The copy is
    // made here under a collection at every allocation, and its stack is
    // an allocation made after it: the copy has to be rooted by then.
    CHECK(page->boolean("(function () { var e = new DOMException('gone', 'NotFoundError'); var c = structuredClone(e);"
                        " return c instanceof DOMException && c !== e && c.name === 'NotFoundError' && c.message === 'gone'"
                        " && c.code === 8 && typeof c.stack === 'string' && c.stack === e.stack; })()"));
    CHECK(page->boolean("(function () { var shared = {}; var a = [1, , 3]; a.extra = 'x'; var o = { z: 1, a: a, s1: shared, s2: shared }; o.self = o;"
                        " var c = structuredClone(o);"
                        " return Object.keys(c).join() === 'z,a,s1,s2,self' && Array.isArray(c.a) && !(1 in c.a) && c.a.length === 3"
                        " && c.a.extra === 'x' && c.s1 === c.s2 && c.s1 !== shared && c.self === c; })()"));
    CHECK(page->boolean("(function () { var f = structuredClone(new File(['abc'], 'n.txt', { type: 'text/plain', lastModified: 42 }));"
                        " return f instanceof File && f.name === 'n.txt' && f.size === 3 && f.type === 'text/plain' && f.lastModified === 42; })()"));
    CHECK_EQ(page->string("(function () { function refused(v, t) { try { structuredClone(v, t ? { transfer: t } : undefined); }"
                          " catch (e) { return e instanceof DOMException && e.name === 'DataCloneError' && e.code === 25; } return false; }"
                          " var detached = new ArrayBuffer(1); structuredClone(detached, { transfer: [detached] }); var buffer = new ArrayBuffer(1);"
                          " return [refused(function () {}), refused(Symbol('s')), refused(new WeakMap()), refused(new Proxy({}, {})), refused(new Response()),"
                          " refused(detached), refused(buffer, [buffer, buffer]), refused(1, [new Blob()])].join(); })()"),
        "true,true,true,true,true,true,true,true");
    CHECK(page->boolean("(function () { var t = new Uint8Array([1, 2]).buffer; var moved = structuredClone({ t: t }, { transfer: [t] });"
                        " return t.byteLength === 0 && moved.t.byteLength === 2 && new Uint8Array(moved.t)[1] === 2; })()"));
    // A getter's throw is the clone's.
    CHECK(page->boolean("(function () { var thrown = new Error('mine'); try { structuredClone({ get x() { throw thrown; } }); } catch (e) { return e === thrown; } return false; })()"));
    CHECK_EQ(page->console, "");
}

// A clone is made in the realm the specification names: structuredClone's in
// its this's realm; window.postMessage's and a port's in the receiving
// window's, at delivery, after the sender's call has serialized it — so a
// value that cannot be cloned throws at the call, a transferred buffer is
// detached at once, and a transferred port arrives in the event's ports,
// entangled with the port that stayed; history's state is a clone taken
// before the URL is judged.
void test_structured_clone_across_realms()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        answer.url = *net::parse_url("about:srcdoc");
        answer.origin = base;
        answer.srcdoc = true;
        if (policy)
            answer.policy = *policy;
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<iframe id=f srcdoc="<script>var got = []; addEventListener('message', function (e) { got.push(e); });</script>"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    page->eval("var frameWindow = document.getElementById('f').contentWindow;");
    CHECK(page->boolean("(function () { var made = frameWindow.structuredClone.call(window, new frameWindow.Array(1));"
                        " return made instanceof Array && !(made instanceof frameWindow.Array) && made.length === 1 && !(0 in made); })()"));
    CHECK(page->boolean("frameWindow.structuredClone(new Date(0)) instanceof frameWindow.Date"));
    page->eval("var sent = { list: [1] }; frameWindow.postMessage(sent, '*');"
               " var channel = new MessageChannel(); var buffer = new ArrayBuffer(4);"
               " frameWindow.postMessage({ buffer: buffer }, '*', [channel.port2, buffer]);"
               " var detachedAtOnce = buffer.byteLength === 0;"
               " var back = null; channel.port1.onmessage = function (m) { back = m.data; };");
    CHECK(page->boolean("(function () { try { frameWindow.postMessage(function () {}, '*'); } catch (e) { return e.name === 'DataCloneError'; } return false; })()"));
    CHECK(page->boolean("detachedAtOnce"));
    page->realm->run_pending();
    CHECK(page->boolean("frameWindow.got.length === 2 && frameWindow.got[0].data !== sent && frameWindow.got[0].data.list instanceof frameWindow.Array"
                        " && frameWindow.got[0].data.list[0] === 1"));
    CHECK(page->boolean("(function () { var e = frameWindow.got[1]; return e.ports.length === 1 && e.ports[0] instanceof frameWindow.MessagePort"
                        " && e.data.buffer instanceof frameWindow.ArrayBuffer && e.data.buffer.byteLength === 4; })()"));
    page->eval("frameWindow.got[1].ports[0].postMessage({ word: 'back' });");
    page->realm->run_pending();
    CHECK(page->boolean("back !== null && back.word === 'back' && back instanceof Object"));
    page->eval("var payload = { n: 1 }; var received = null; var second = new MessageChannel();"
               " second.port2.onmessage = function (e) { received = e.data; }; second.port1.postMessage(payload);");
    page->realm->run_pending();
    CHECK(page->boolean("received !== null && received !== payload && received.n === 1"));
    CHECK(page->boolean("(function () { var state = { deep: [1] }; history.pushState(state, ''); return history.state !== state && history.state.deep[0] === 1; })()"));
    CHECK(page->boolean("(function () { var before = history.state; try { history.pushState(function () {}, ''); } catch (e) {"
                        " return e.name === 'DataCloneError' && history.state === before; } return false; })()"));
    CHECK(page->boolean("(function () { var before = history.state; try { history.pushState({ x: 1 }, '', 'https://other.test/'); } catch (e) {"
                        " return e.name === 'SecurityError' && history.state === before; } return false; })()"));
    CHECK_EQ(page->console, "");
    page.reset();
}

// A message keeps what it transfers. The transfer list stays alive while the
// rest of window.postMessage's options are converted, so a getter that drops
// the list's last reference and allocates frees nothing the call still reads;
// a transferred port that nothing else reaches lives on while its message
// waits in a task or in the queue of a port not yet started, and still
// carries a reply; the messages in a port's queue, one already in a task
// among them, go with the port when it is transferred, in their order; and a
// port may not transfer itself.
void test_a_message_keeps_what_it_transfers()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        answer.url = *net::parse_url("about:srcdoc");
        answer.origin = base;
        answer.srcdoc = true;
        if (policy)
            answer.policy = *policy;
        return answer;
    };
    auto page = std::make_unique<Page>(R"HTML(<!DOCTYPE html>
<iframe id=f srcdoc="<script>var got = []; addEventListener('message', function (e) { got.push(e.data); if (e.ports.length) e.ports[0].postMessage('reply to ' + e.data); });</script>"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    page->eval("var frameWindow = document.getElementById('f').contentWindow;"
               " function junk() { var made = []; for (var i = 0; i < 50; ++i) made.push({ i: i }); return made.length; }");
    // The list's only reference is the generator's, or the array the getter
    // empties.
    page->eval("frameWindow.postMessage('generated', { transfer: (function* () { yield new ArrayBuffer(64); })(),"
               " get targetOrigin() { junk(); return '*'; } });"
               " var emptied = [new ArrayBuffer(64)];"
               " frameWindow.postMessage('emptied', { transfer: emptied, get targetOrigin() { emptied.length = 0; junk(); return '*'; } });");
    page->realm->run_pending();
    CHECK_EQ(page->string("frameWindow.got.join()"), "generated,emptied");
    // A port reached only through the window message carrying it.
    page->eval("(function () { var c = new MessageChannel(); c.port1.onmessage = function (e) { window.inFlight = e.data; };"
               " frameWindow.postMessage('in flight', '*', [c.port2]); })();");
    page->eval("junk();");
    page->realm->run_pending();
    page->realm->run_pending();
    CHECK(page->boolean("window.inFlight === 'reply to in flight'"));
    // A port reached only through the queue of a port that has not started.
    page->eval("(function () { var carrier = new MessageChannel(); window.carried = carrier.port2;"
               " var inner = new MessageChannel(); inner.port1.onmessage = function (e) { window.queued = e.data; };"
               " carrier.port1.postMessage('queued', [inner.port2]); })();");
    page->eval("junk();");
    page->eval("carried.onmessage = function (e) { e.ports[0].postMessage('reply to ' + e.data); };");
    page->realm->run_pending();
    page->realm->run_pending();
    CHECK(page->boolean("window.queued === 'reply to queued'"));
    // One message already in a task for the port, one sent once it has moved.
    page->eval("var order = []; var moving = new MessageChannel(); moving.port2.onmessage = function (e) { order.push('old ' + e.data); };"
               " moving.port1.postMessage('sent before the move');"
               " var moved = structuredClone(moving.port2, { transfer: [moving.port2] });"
               " moved.onmessage = function (e) { order.push('new ' + e.data); };"
               " moving.port1.postMessage('sent after the move');");
    page->realm->run_pending();
    page->realm->run_pending();
    CHECK_EQ(page->string("order.join()"), "new sent before the move,new sent after the move");
    // A port in its own transfer list: a DataCloneError, and the port still works.
    page->eval("var selfish = new MessageChannel(); var stillWorks = null; selfish.port2.onmessage = function (e) { stillWorks = e.data; };"
               " var refusedItself = (function () { try { selfish.port1.postMessage(0, [selfish.port1]); } catch (e) {"
               " return e instanceof DOMException && e.name === 'DataCloneError'; } return false; })();"
               " selfish.port1.postMessage('still');");
    page->realm->run_pending();
    CHECK(page->boolean("refusedItself"));
    CHECK(page->boolean("stillWorks === 'still'"));
    CHECK_EQ(page->console, "");
    page.reset();
}

// A platform object that is not serializable is a DataCloneError, whatever
// the bindings build it as, while an ordinary object made from an
// interface's prototype is cloned as the ordinary object it is. A delivered
// message's ports are a frozen array, the same one at every read. And
// window.postMessage picks its overload as WebIDL does, by the number of
// arguments: with three, the second is the target origin as a string and the
// third the transfer sequence; with two, an object, null or undefined is the
// options dictionary.
void test_platform_objects_and_message_arrivals()
{
    auto page = loaded("<!DOCTYPE html><p>platform</p>");
    CHECK_EQ(page->string("(function () { function clone(v) { try { structuredClone(v); return 'cloned'; } catch (e) { return e.name; } }"
                          " return [location, history, navigator, screen, document.implementation, new DOMParser(), new TextEncoder(),"
                          " document.createAttribute('a'), new AbortController(), new MessageChannel()].map(clone).join(); })()"),
        "DataCloneError,DataCloneError,DataCloneError,DataCloneError,DataCloneError,DataCloneError,DataCloneError,DataCloneError,DataCloneError,DataCloneError");
    CHECK(page->boolean("(function () { var c = structuredClone(Object.create(Location.prototype)); return Object.getPrototypeOf(c) === Object.prototype; })()"));
    CHECK_EQ(page->string("(function () { function outcome(f) { try { f(); return 'ok'; } catch (e) { return e.name; } }"
                          " return [outcome(function () { postMessage(1, { targetOrigin: '*' }, 5); }),"
                          " outcome(function () { postMessage(1, { targetOrigin: '*' }, []); }),"
                          " outcome(function () { postMessage(1, { targetOrigin: '*' }, undefined); }),"
                          " outcome(function () { postMessage(1, null); }), outcome(function () { postMessage(1, undefined); })].join(); })()"),
        "TypeError,SyntaxError,SyntaxError,ok,ok");
    page->realm->run_pending();
    page->eval("var arrivals = []; addEventListener('message', function (e) { arrivals.push(e); });"
               " postMessage('bare', '*'); var channel = new MessageChannel(); postMessage('with a port', '*', [channel.port1]);");
    page->realm->run_pending();
    CHECK(page->boolean("arrivals.length === 2 && arrivals[0].ports.length === 0 && arrivals[1].ports.length === 1"
                        " && arrivals.every(function (e) { return Array.isArray(e.ports) && Object.isFrozen(e.ports) && e.ports === e.ports; })"));
    CHECK_EQ(page->console, "");
}

// A frame's scripts measure the frame's own document, laid out at the size
// its container has in the page's layout: its viewport, its boxes and its
// computed styles are its own, not the page's and not nothing.
void test_a_frame_measures_itself()
{
    bindings::HostHooks hooks;
    hooks.viewport_width = 1280;
    hooks.viewport_height = 900;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy*,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        answer.url = *net::parse_url("about:srcdoc");
        answer.origin = base;
        answer.srcdoc = true;
        return answer;
    };
    // The page's layout, as its host would answer: the iframe's border box.
    hooks.layout_box = [](dom::Element const& element) -> std::optional<bindings::LayoutBox> {
        if (element.is_html("iframe"))
            return bindings::LayoutBox { 10, 20, 400, 580 };
        return std::nullopt;
    };
    Page page(R"HTML(<!DOCTYPE html>
<iframe id=f srcdoc="<!DOCTYPE html><style>body{margin:0} #w{padding:24px;height:66px;border:2px solid;font-size:20px}</style><div id=w><span id=s>x</span></div>
<script>var w = document.getElementById('w'), cs = getComputedStyle(w), root = document.documentElement;
window.facts = [innerWidth, innerHeight, root.clientWidth, root.clientHeight, w.offsetWidth, w.offsetHeight, w.clientWidth, w.clientHeight,
  w.clientTop, w.clientLeft, cs.width, cs.height, cs.paddingLeft, cs.fontSize, w.getBoundingClientRect().width, matchMedia('(max-width: 500px)').matches].join();</script>"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page.load();
    CHECK_EQ(page.string("document.getElementById('f').contentWindow.facts"),
        std::string("400,580,400,580,400,118,396,114,2,2,348px,66px,24px,20px,400,true"));
    // The page's own window is still the page's.
    CHECK_EQ(page.string("[innerWidth, innerHeight, matchMedia('(max-width: 500px)').matches].join()"), std::string("1280,900,false"));
    // A change to the frame's document is measured afresh.
    CHECK_EQ(page.string("var inner = document.getElementById('f').contentWindow; inner.document.getElementById('w').style.height = '100px';"
                         " String(inner.document.getElementById('w').offsetHeight)"),
        std::string("152"));
}

// getComputedStyle reads back the flex, grid, gap, alignment, radius and
// outline properties, the box shorthands and the custom properties, each as
// the shipping engines spell it; an alignment keyword as written, never the
// synonym layout treats it as; and a computed style lists its properties.
void test_the_computed_layout_properties()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy*,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        answer.url = *net::parse_url("about:srcdoc");
        answer.origin = base;
        answer.srcdoc = true;
        return answer;
    };
    Page page(R"HTML(<!DOCTYPE html>
<iframe id=f srcdoc="<!DOCTYPE html><style>
#x { display: flex; flex-flow: column wrap; justify-content: start; align-items: center; align-content: space-between; gap: 10px 20px; --Accent:  red ; margin: 1px 2px; }
#i { flex: 2 3 40px; order: -1; align-self: safe end; }
#g { display: grid; grid-template-columns: [a] 100px 1fr minmax(50px, auto) [b]; grid-template-areas: 'h h' 'n .'; grid-auto-flow: column dense; row-gap: 5%; place-items: start end; }
#c { grid-column: 2 / span 3; grid-row-start: -1; justify-self: last baseline; }
#b { border: 2px solid rgb(0, 0, 255); border-top-left-radius: 4px 8px; outline: 3px solid rgb(255, 0, 0); outline-offset: 2px; }
</style><div id=x><span id=i>i</span></div><div id=g><span id=c>c</span></div><div id=b>b</div><p id=p>p</p>
<script>function cs(id) { return getComputedStyle(document.getElementById(id)); }
var x = cs('x'), i = cs('i'), g = cs('g'), c = cs('c'), b = cs('b'), p = cs('p');
window.flex = [x.flexDirection, x.flexWrap, x.flexFlow, x.justifyContent, x.alignItems, x.alignContent, x.gap, x.rowGap, x.columnGap,
  i.flex, i.flexGrow, i.flexShrink, i.flexBasis, i.order, i.alignSelf].join('|');
window.initial = [p.justifyContent, p.alignItems, p.alignContent, p.alignSelf, p.gap, p.flex, p.order, p.gridTemplateColumns, p.gridArea,
  p.borderRadius, p.outlineStyle, p.outlineWidth].join('|');
window.grid = [g.gridTemplateColumns, g.gridTemplateAreas, g.gridAutoFlow, g.rowGap, g.placeItems, g.justifyItems,
  c.gridColumn, c.gridRowStart, c.justifySelf].join('|');
window.box = [b.borderTopLeftRadius, b.borderRadius, b.borderWidth, b.border, b.outline, b.outlineOffset, x.margin, x.padding].join('|');
window.custom = [x.getPropertyValue('--Accent'), x.getPropertyValue('--accent') === '', cs('i').getPropertyValue('--Accent')].join('|');
var names = []; for (var k = 0; k < x.length; ++k) names.push(x.item(k));
window.listed = [x.length > 100, names.indexOf('flex-direction') >= 0, names.indexOf('row-gap') >= 0, names[names.length - 1], x[0] === undefined || x[0] === names[0]].join('|');
</script>"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page.load();
    auto const inner = [&](std::string const& name) { return page.string("document.getElementById('f').contentWindow." + name); };
    CHECK_EQ(inner("flex"), std::string("column|wrap|column wrap|start|center|space-between|10px 20px|10px|20px|2 3 40px|2|3|40px|-1|safe end"));
    CHECK_EQ(inner("initial"), std::string("normal|normal|normal|auto|normal|0 1 auto|0|none|auto|0px|none|0px"));
    CHECK_EQ(inner("grid"), std::string("[a] 100px 1fr minmax(50px, auto) [b]|\"h h\" \"n .\"|column dense|5%|start end|end|2 / span 3|-1|last baseline"));
    CHECK_EQ(inner("box"), std::string("4px 8px|4px 0px 0px / 8px 0px 0px|2px|2px solid rgb(0, 0, 255)|rgb(255, 0, 0) solid 3px|2px|1px 2px|0px"));
    CHECK_EQ(inner("custom"), std::string("red|true|red"));
    CHECK_EQ(inner("listed"), std::string("true|true|true|--Accent|true"));
    CHECK_EQ(page.console, "");
}

// getComputedStyle(element, pseudo) answers the pseudo-element's own style
// (CSSOM §9.1): a ::before with a box, an ::after a rule styles but gives no
// content (content: normal computes to none there), the legacy one-colon
// names, ::first-line and ::first-letter, a ::marker no rule addresses (what
// it inherits), a rule whose selector reads the elements above, and the
// answer kept live as the page changes. A pseudo-element's width is its
// computed value, never the element's box.
void test_the_computed_style_of_a_pseudo_element()
{
    LaidOutPage laid(R"HTML(<!DOCTYPE html><style>
#a { color: rgb(1, 2, 3); width: 200px }
#a::before { content: "x"; color: rgb(255, 0, 0) }
#a::after { color: rgb(0, 0, 255) }
#a::first-line { color: rgb(0, 128, 0) }
#a::first-letter { font-size: 30px }
.wrap > #b::before { content: "z" }
.wrap.on > #b::before { content: "on" }
td:after { content: "y" }
#w::before { content: ""; display: block; width: 30px; height: 12px; padding: 3px; border: 1px solid }
#b::after { content: open-quote attr(id) counter(c, lower-roman) counters(c, ".") "q\"" / "alt" }
</style><div class=wrap id=w><div id=a>text</div><div id=b></div></div><table><tr><td id=t>c</td></tr></table>)HTML");
    Page& page = *laid.page;
    auto const read = [&](std::string const& id, std::string const& pseudo, std::string const& property) {
        return page.string("getComputedStyle(document.getElementById('" + id + "'), '" + pseudo + "').getPropertyValue('" + property + "')");
    };
    CHECK_EQ(read("a", "::before", "content"), "\"x\"");
    CHECK_EQ(read("a", ":before", "color"), "rgb(255, 0, 0)");
    CHECK_EQ(read("a", "::after", "color"), "rgb(0, 0, 255)");
    CHECK_EQ(read("a", "::after", "content"), "none");
    CHECK_EQ(read("a", "", "content"), "normal");
    CHECK_EQ(read("a", "::first-line", "color"), "rgb(0, 128, 0)");
    CHECK_EQ(read("a", ":first-letter", "font-size"), "30px");
    CHECK_EQ(read("a", "::marker", "color"), "rgb(1, 2, 3)");
    CHECK_EQ(read("a", "::before", "width"), "auto"); // an inline box has none to measure
    CHECK_EQ(read("b", "::after", "width"), "auto");
    CHECK_EQ(read("w", "::before", "width"), "30px"); // its laid-out box, not the element's
    CHECK_EQ(read("w", "::before", "height"), "12px");
    CHECK_EQ(read("a", "", "width"), "200px");
    CHECK_EQ(read("b", "::before", "content"), "\"z\"");
    CHECK_EQ(read("t", ":after", "content"), "\"y\"");
    CHECK_EQ(page.string("getComputedStyle(document.getElementById('b'), '::after').content"),
        "open-quote \"b\" counter(c, lower-roman) counters(c, \".\") \"q\\\"\" / \"alt\"");
    CHECK_EQ(page.string("getComputedStyle(document.getElementById('a'), '::before').color"), "rgb(255, 0, 0)");
    CHECK(page.boolean("getComputedStyle(document.getElementById('a'), '::after').length > 100"));
    // Live: the same object answers for the page as it is now.
    CHECK_EQ(page.string("(function () { var s = getComputedStyle(document.getElementById('b'), '::before'); var was = s.content;"
                         " document.getElementById('w').classList.add('on'); return was + '|' + s.content; })()"),
        "\"z\"|\"on\"");
    CHECK_EQ(page.console, "");
}

// A computed style with no style behind it lists nothing and reads "": an
// element out of the document, and a second argument that starts with a
// colon and names no pseudo-element the engine knows (CSSOM §9.1). One that
// does, or one with no colon, still answers.
void test_the_computed_style_with_none_behind_it()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy*,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        answer.url = *net::parse_url("about:srcdoc");
        answer.origin = base;
        answer.srcdoc = true;
        return answer;
    };
    Page page(R"HTML(<!DOCTYPE html>
<iframe id=f srcdoc="<!DOCTYPE html><p id=p style='color: rgb(0, 128, 0)'>p</p>
<script>var p = document.getElementById('p');
function n(arg) { return getComputedStyle(p, arg).length; }
var loose = document.createElement('div');
window.detached = [getComputedStyle(loose).length, getComputedStyle(loose).color].join('|');
window.empty = ['::bogus', '::-webkit-file-upload-button', '::highlight(1)', ':highlight(name)', '::picker(div)', '::highlight(name)a',
  '::before(x)', ':marker', '::view-transition-new(*)'].map(n).join('|');
window.answers = ['::before', ':after', '::highlight( n\\61me )', '::highlight(name', '::picker(select)', 'notapseudo', '', null].map(function (a) { return n(a) > 0; }).join('|');
window.color = [getComputedStyle(p, 'notapseudo').color, getComputedStyle(p, '::nope').color].join('|');
</script>"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page.load();
    auto const inner = [&](std::string const& name) { return page.string("document.getElementById('f').contentWindow." + name); };
    CHECK_EQ(inner("detached"), std::string("0|"));
    CHECK_EQ(inner("empty"), std::string("0|0|0|0|0|0|0|0|0"));
    CHECK_EQ(inner("answers"), std::string("true|true|true|true|true|true|true|true"));
    CHECK_EQ(inner("color"), std::string("rgb(0, 128, 0)|"));
    CHECK_EQ(page.console, "");
}

// appearance computes to the keyword as written, the built-in sheet's `auto`
// on a button and the initial `none` elsewhere, under both spellings; and a
// style object finds the attribute of every property it supports on its
// prototype, never as its own.
void test_the_computed_appearance()
{
    bindings::HostHooks hooks;
    hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy*,
                               std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const&) -> std::optional<bindings::FrameDocument> {
        dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
        if (!srcdoc)
            return std::nullopt;
        bindings::FrameDocument answer;
        answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
        answer.content_type = "text/html";
        answer.url = *net::parse_url("about:srcdoc");
        answer.origin = base;
        answer.srcdoc = true;
        return answer;
    };
    Page page(R"HTML(<!DOCTYPE html>
<iframe id=f srcdoc="<!DOCTYPE html><div id=d></div><button id=b>Go</button><button id=c style='appearance: Textfield'>x</button><button id=n style='-webkit-appearance: none'>y</button>
<script>function cs(id) { return getComputedStyle(document.getElementById(id)); } var s = cs('b');
window.facts = [s.appearance, s.webkitAppearance, s.getPropertyValue('-webkit-appearance'), cs('d').appearance, cs('c').appearance, cs('n').appearance].join();
window.names = ['color' in s, 'webkitAppearance' in s, 'WebkitAppearance' in s, 'Color' in s, 'fooBar' in s, s.hasOwnProperty('setProperty'), typeof s.setProperty].join();
var made = 0; for (var i = 0; i < 5000; ++i) if (('madeUp' + i) in s) ++made;
window.after = [made, 'color' in s, 'webkitAppearance' in s, 'madeUp1' in s].join();
var P = CSSStyleDeclaration.prototype, t = document.getElementById('d').style;
window.owner = [s.hasOwnProperty('color'), Object.getOwnPropertyDescriptor(s, 'color') === undefined, t.hasOwnProperty('backgroundColor'), P.hasOwnProperty('backgroundColor'), typeof Object.getOwnPropertyDescriptor(P, 'color').get, t.color = 'red', document.getElementById('d').getAttribute('style'), delete P.color, 'color' in t, 'color' in s].join();</script>"></iframe>)HTML",
        "https://example.test/dir/page.html", std::move(hooks));
    page.load();
    CHECK_EQ(page.string("document.getElementById('f').contentWindow.facts"), std::string("auto,auto,auto,none,textfield,none"));
    CHECK_EQ(page.string("document.getElementById('f').contentWindow.names"), std::string("true,true,true,false,false,false,function"));
    // More made-up names than the store of answers keeps: it starts again,
    // and the answers stay right.
    CHECK_EQ(page.string("document.getElementById('f').contentWindow.after"), std::string("0,true,true,false"));
    // The attributes are the prototype's accessors, as a browser has them,
    // never a style object's own; writing one sets the declaration, and a
    // deleted one is gone from every style object.
    CHECK_EQ(page.string("document.getElementById('f').contentWindow.owner"), std::string("false,true,false,true,function,red,color: red;,true,false,false"));
}

// A script runs once, and only in a document that has a window: a copy of one
// that has started has started too, and one put into a document made by
// `new Document()`, createHTMLDocument or a clone never runs — a page that
// clones itself into such a document must not run itself again inside it.
void test_scripts_that_must_not_run_again()
{
    Page page(R"HTML(<!DOCTYPE html><body><script id=first>window.runs = (window.runs || 0) + 1;</script><script>
      var made = new Document();
      made.appendChild(document.documentElement.cloneNode(true));
      var other = document.implementation.createHTMLDocument();
      var inside = document.createElement('script');
      inside.textContent = 'window.runs += 100';
      other.body.appendChild(inside);
      var copy = document.cloneNode(true);
      var again = document.getElementById('first').cloneNode(true);
      document.body.appendChild(again);
      var imported = document.importNode(document.getElementById('first'), true);
      document.body.appendChild(imported);
      var fresh = document.createElement('script');
      fresh.textContent = 'window.runs += 10';
      document.body.appendChild(fresh);
      // One that started where it could not run stays started.
      document.body.appendChild(inside);
    </script>)HTML");
    page.load();
    CHECK_EQ(page.number("runs"), 11.0);
    CHECK_EQ(page.string("String(made.querySelectorAll('script').length) + copy.querySelectorAll('script').length"), std::string("22"));
    CHECK_EQ(page.console, std::string(""));
}

// An interface's constructor makes what new.target names (WebIDL §3.7.1): a
// class that extends EventTarget, Event or URL gets an object of its own
// prototype, with the interface's members still working on it.
void test_interface_constructors_make_what_new_target_names()
{
    Page page("<!DOCTYPE html><body></body>");
    page.load();
    page.eval(R"JS(
        function made(Base, args) {
            class Mine extends Base { constructor() { super(...args); this.mark = 1; } hello() { return 'hi'; } }
            var one = new Mine();
            return one instanceof Mine && one instanceof Base && Object.getPrototypeOf(one) === Mine.prototype && one.hello() === 'hi';
        }
    )JS");
    CHECK(page.boolean("made(EventTarget, [])"));
    CHECK(page.boolean("made(Event, ['x'])"));
    CHECK(page.boolean("made(CustomEvent, ['x'])"));
    CHECK(page.boolean("made(URL, ['https://a.test/'])"));
    CHECK(page.boolean("made(Headers, [])"));
    CHECK(page.boolean("made(AbortController, [])"));
    CHECK(page.boolean("made(MutationObserver, [function () {}])"));
    CHECK(page.boolean("made(DocumentFragment, [])"));
    CHECK(page.boolean("made(VTTCue, [0, 1, 'text'])"));
    // The legacy factory functions too.
    CHECK(page.boolean("made(Image, [])"));
    CHECK(page.boolean("made(Audio, [])"));
    CHECK(page.boolean("made(Option, [])"));
    // It is still the interface's object: its own members answer on it.
    CHECK_EQ(page.string("(function () { class Ping extends Event { constructor() { super('ping', { bubbles: true }); } }"
                         " var e = new Ping(); return e.type + ' ' + e.bubbles; })()"),
        "ping true");
    CHECK_EQ(page.string("(function () { class Bus extends EventTarget { fire() { var got = 'nothing';"
                         " this.addEventListener('x', function (e) { got = e.type + ' ' + (e.target === this); }.bind(this));"
                         " this.dispatchEvent(new Event('x')); return got; } } return new Bus().fire(); })()"),
        "x true");
    // Reflect.construct names the prototype the same way; a new.target whose
    // prototype is no object leaves the interface's own.
    CHECK(page.boolean("(function () { function Other() {} return Object.getPrototypeOf(Reflect.construct(EventTarget, [], Other)) === Other.prototype; })()"));
    CHECK(page.boolean("(function () { function Other() {} Other.prototype = 1;"
                       " return Object.getPrototypeOf(Reflect.construct(EventTarget, [], Other)) === EventTarget.prototype; })()"));
    CHECK(page.boolean("Object.getPrototypeOf(new EventTarget()) === EventTarget.prototype"));
    CHECK_EQ(page.console, "");
}

// A blob: URL is answered from the blob URL store for a classic script, a
// module and fetch(); one revoked, or asked with another method, is a
// network error.
// fetch() and XMLHttpRequest with a loader that answers on threads of its
// own (perform_fetch_later): the page's thread waits for nothing — the
// call returns, the pump runs with the answer not in yet — and the answer
// comes in a later pump, the same as the synchronous path gives; a
// preflight goes before its request; the page's policy judges the request
// on the loader's thread through its copy, and the refusal is told here.
void test_fetch_and_xhr_off_the_page_thread()
{
    struct Loader {
        std::mutex mutex;
        std::map<std::string, net::FetchResponse> responses;
        std::vector<std::string> requests;
        std::vector<std::thread> threads;
        std::thread::id page_thread = std::this_thread::get_id();
        bool on_page_thread = false;
        std::atomic<int> wakes { 0 };
    };
    auto loader = std::make_shared<Loader>();
    net::FetchResponse json;
    json.status = 200;
    json.status_text = "OK";
    json.headers.push_back({ "Content-Type", "application/json" });
    std::string const body = "{\"a\":1}";
    json.body.assign(body.begin(), body.end());
    loader->responses["https://example.test/api"] = json;
    net::FetchResponse allowed = json;
    allowed.headers.push_back({ "Access-Control-Allow-Origin", "*" });
    allowed.headers.push_back({ "Access-Control-Allow-Methods", "PUT" });
    allowed.headers.push_back({ "Access-Control-Allow-Headers", "x-custom" });
    loader->responses["https://other.test/open"] = allowed;
    loader->responses["https://other.test/plain"] = json;
    auto policy = std::make_shared<net::ContentSecurityPolicy>(*net::parse_url("https://example.test/dir/page.html"));
    std::vector<std::string> reported;
    policy->set_reporter([&reported](std::string_view message) { reported.emplace_back(message); });
    policy->add_header("connect-src 'self' https://other.test", false);
    bindings::HostHooks hooks;
    hooks.policy = policy.get();
    hooks.fetch_in_background = [loader](net::Url const& target, net::ResourceRequest const& request, net::RequestGuard const& guard,
                                    std::function<void(net::FetchResult const&)> done) {
        std::lock_guard<std::mutex> const lock(loader->mutex);
        loader->threads.emplace_back([loader, target, request, guard, done = std::move(done)] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            net::FetchResult result;
            {
                std::lock_guard<std::mutex> const inner(loader->mutex);
                if (std::this_thread::get_id() == loader->page_thread)
                    loader->on_page_thread = true;
                loader->requests.push_back(request.method + " " + target.serialize());
                if (std::optional<std::string> refused = guard.refusal ? guard.refusal(target, false) : std::nullopt) {
                    result.error = *refused;
                } else if (auto const it = loader->responses.find(target.serialize()); it != loader->responses.end()) {
                    result.response = it->second;
                    result.response->final_url = target;
                } else {
                    result.error = "no such resource";
                }
            }
            done(result);
        });
        return true;
    };
    auto page = std::make_unique<Page>("<!DOCTYPE html><p>x", "https://example.test/dir/page.html", hooks);
    page->load();
    page->realm->set_wake_loop([loader] { ++loader->wakes; });
    // Pumps until `done` holds, two seconds at most.
    auto const pump_until = [&](std::string_view done) {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!page->boolean(done) && std::chrono::steady_clock::now() < deadline) {
            page->realm->run_pending();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return page->boolean(done);
    };

    page->eval("var out = []; fetch('/api').then(function (r) { out.push(r.status + ':' + r.type + ':' + r.url); return r.json(); }).then(function (j) { out.push(j.a); });");
    // The request's task runs; the answer is not in, and nothing waited for it.
    page->realm->run_pending();
    CHECK_EQ(page->number("out.length"), 0);
    CHECK(pump_until("out.length === 2"));
    CHECK_EQ(page->string("out.join('|')"), "200:basic:https://example.test/api|1");
    CHECK(loader->wakes.load() >= 1);

    // A preflight before a PUT with a custom header, the two in order.
    {
        std::lock_guard<std::mutex> const lock(loader->mutex);
        loader->requests.clear();
    }
    page->eval("out = []; fetch('https://other.test/open', { method: 'PUT', headers: { 'X-Custom': '1' }, body: 'b' }).then(function (r) { out.push(r.status); });");
    CHECK(pump_until("out.length === 1"));
    CHECK_EQ(page->string("out.join()"), "200");
    {
        std::lock_guard<std::mutex> const lock(loader->mutex);
        CHECK_EQ(loader->requests.size(), 2u);
        if (loader->requests.size() == 2) {
            CHECK_EQ(loader->requests[0], "OPTIONS https://other.test/open");
            CHECK_EQ(loader->requests[1], "PUT https://other.test/open");
        }
    }

    // A picture a script makes comes the same way: the page goes on
    // meanwhile, with nothing to draw yet, and hears of it once. It is the
    // policy's img-src that judges it, and not its connect-src.
    {
        Bitmap green(1, 1);
        green.set_pixel(0, 0, Color::rgb(0, 128, 0));
        net::FetchResponse picture = json;
        picture.headers = { { "Content-Type", "image/png" } };
        picture.body = encode_png(green);
        std::lock_guard<std::mutex> const lock(loader->mutex);
        loader->requests.clear();
        loader->responses["https://example.test/green.png"] = picture;
        loader->responses["https://pictures.test/green.png"] = picture;
    }
    page->eval("out = []; var context = document.createElement('canvas').getContext('2d');"
               "var green = function () { return context.getImageData(5, 5, 1, 1).data.join(); };"
               "var made = new Image(); made.onload = function () { out.push('load ' + made.naturalWidth); };"
               "made.onerror = function () { out.push('error'); }; made.src = '/green.png'; made.src = '/green.png';");
    page->realm->run_pending();
    CHECK_EQ(page->string("context.drawImage(made, 0, 0, 10, 10); [out.length, made.complete, green()].join('|')"), "0|false|0,0,0,0");
    CHECK(pump_until("out.length === 1"));
    CHECK_EQ(page->string("out.join() + '|' + made.complete"), "load 1|true");
    CHECK_EQ(page->string("context.drawImage(made, 0, 0, 10, 10); green()"), "0,128,0,255");
    page->eval("out = []; made.src = '/missing.png'; made.src = 'https://pictures.test/green.png';");
    CHECK(pump_until("out.length === 1"));
    CHECK_EQ(page->string("out.join()"), "load 1");
    page->eval("out = []; made.src = '/missing.png';");
    CHECK(pump_until("out.length === 1"));
    CHECK_EQ(page->string("out.join()"), "error");
    {
        std::lock_guard<std::mutex> const lock(loader->mutex);
        CHECK_EQ(std::count(loader->requests.begin(), loader->requests.end(), "GET https://example.test/green.png"), 1);
    }
    // One that did not come is asked for again when the source is set again,
    // and one another image already has is there at once, its load event to come.
    {
        std::lock_guard<std::mutex> const lock(loader->mutex);
        loader->responses["https://example.test/missing.png"] = loader->responses["https://example.test/green.png"];
        loader->requests.clear();
    }
    page->eval("out = []; made.src = '/missing.png';");
    CHECK(!page->boolean("made.complete"));
    CHECK(pump_until("out.length === 1"));
    CHECK_EQ(page->string("out.join()"), "load 1");
    page->eval("out = []; var again = new Image(); again.onload = function () { out.push('again'); }; again.src = '/missing.png';");
    CHECK_EQ(page->string("again.complete + '|' + again.naturalWidth + '|' + out.length"), "true|1|0");
    CHECK(pump_until("out.length === 1"));
    page->eval("out = []; var shared = new Image(); shared.crossOrigin = ''; shared.src = '/missing.png';");
    CHECK(!page->boolean("shared.complete"));
    {
        std::lock_guard<std::mutex> const lock(loader->mutex);
        CHECK_EQ(std::count(loader->requests.begin(), loader->requests.end(), "GET https://example.test/missing.png"), 1);
    }

    // The CORS check fails on another origin's answer without the header.
    page->eval("out = []; fetch('https://other.test/plain').catch(function (e) { out.push(e.name); });");
    CHECK(pump_until("out.length === 1"));
    CHECK_EQ(page->string("out.join()"), "TypeError");

    // The policy refuses on the loader's thread; the page's own policy
    // counts it and reports it.
    std::size_t const refusals_before = policy->refusals();
    page->eval("out = []; fetch('https://third.test/x').catch(function (e) { out.push(e.name); });");
    CHECK(pump_until("out.length === 1"));
    CHECK_EQ(page->string("out.join()"), "TypeError");
    CHECK_EQ(policy->refusals(), refusals_before + 1);
    CHECK(std::any_of(reported.begin(), reported.end(), [](std::string const& message) { return message.find("third.test") != std::string::npos; }));

    // XMLHttpRequest: the events of a GET, in a later pump.
    page->eval("var log = []; var x = new XMLHttpRequest(); x.onreadystatechange = function () { log.push('rs' + x.readyState); }; x.onload = function () { log.push('load:' + x.status + ':' + x.responseText); }; x.onloadend = function () { log.push('end'); }; x.open('GET', '/api'); x.send();");
    page->realm->run_pending();
    CHECK(page->boolean("log.indexOf('end') < 0"));
    CHECK(pump_until("log.indexOf('end') >= 0"));
    CHECK_EQ(page->string("log.join('|')"), "rs1|rs2|rs3|rs4|load:200:{\"a\":1}|end");

    // A page gone before its answer: the answer finds no page and is let go.
    page->eval("fetch('/api');");
    page->realm->run_pending();
    page.reset();
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> const lock(loader->mutex);
        threads.swap(loader->threads);
        CHECK(!loader->on_page_thread);
    }
    for (std::thread& thread : threads)
        thread.join();
}

void test_blob_urls_are_fetched_from_the_store()
{
    Page page("<!DOCTYPE html><body></body>");
    page.load();
    page.eval(R"JS(
        var out = [];
        var classic = document.createElement('script');
        classic.src = URL.createObjectURL(new Blob(['out.push("classic ran");'], { type: 'text/javascript' }));
        document.body.appendChild(classic);
        classic.onload = function () { out.push('classic load'); };
        classic.onerror = function () { out.push('classic error'); };
        import(URL.createObjectURL(new Blob(['export var answer = 42;'], { type: 'text/javascript' })))
            .then(function (m) { out.push('module ' + m.answer); }, function (e) { out.push('module refused ' + e); });
        fetch(URL.createObjectURL(new Blob(['hello'], { type: 'text/plain' }))).then(function (r) {
            return r.text().then(function (t) { out.push('fetch ' + r.status + ' ' + r.headers.get('content-type') + ' ' + t); });
        });
        var gone = URL.createObjectURL(new Blob(['x']));
        URL.revokeObjectURL(gone);
        fetch(gone).then(function () { out.push('revoked answered'); }, function (e) { out.push('revoked ' + e.name); });
        fetch(URL.createObjectURL(new Blob(['x'])), { method: 'POST' })
            .then(function () { out.push('post answered'); }, function (e) { out.push('post ' + e.name); });
    )JS");
    while (page.realm->run_pending()) { }
    CHECK(page.boolean("out.indexOf('classic ran') >= 0 && out.indexOf('classic load') > out.indexOf('classic ran')"));
    CHECK(page.boolean("out.indexOf('classic error') < 0"));
    CHECK(page.boolean("out.indexOf('module 42') >= 0"));
    CHECK(page.boolean("out.indexOf('fetch 200 text/plain hello') >= 0"));
    CHECK(page.boolean("out.indexOf('revoked TypeError') >= 0"));
    CHECK(page.boolean("out.indexOf('post TypeError') >= 0"));
    // The two refused fetches are said on the console as warnings; nothing is an error.
    CHECK(page.console.find("error:") == std::string::npos);
}

// A module that reaches import.meta before anything in its realm has named
// "url": the hook makes the address's string and then the property's name,
// and the name's cell is an allocation the string must outlive (these pages
// collect at every allocation). The name is spelt in two halves so that the
// parser has not interned it first.
void test_import_meta_url_before_its_name_is_known()
{
    Page page(R"HTML(<!DOCTYPE html><body><script type="module">
var meta = import.meta;
window.out = meta['u' + 'rl'];
</script></body>)HTML");
    page.load();
    while (page.realm->run_pending()) { }
    CHECK_EQ(page.string("out"), "https://example.test/dir/page.html");
}

// Import maps (HTML §8.1.5.2, §8.1.5.3): a bare specifier named to a URL, a
// prefix moved, a scope that overrides for the scripts under it, a later
// map that adds and does not override, and the specifiers that resolve to
// nothing.
void test_import_maps()
{
    Page page(R"HTML(<!DOCTYPE html><head>
<script type="importmap">{ "imports": { "lit": "/lib/v2/lit.js", "lib/": "/lib/v2/", "dep": "/lib/v2/dep.js", "gone": null },
  "scopes": { "/app/": { "dep": "/lib/v2/dep-scoped.js" } } }</script>
<script type="importmap">{ "imports": { "lit": "/lib/v3/lit.js", "extra": "/lib/v2/extra.js" } }</script>
</head><body><script type="module">
import { name as lit } from "lit";
import { name as util } from "lib/util.js";
import { name as dep } from "dep";
import { got, where } from "/app/inner.js";
import { name as extra } from "extra";
window.out = [lit, util, dep, got, where, extra].join('|');
window.resolved = import.meta.resolve('lit') + ' ' + import.meta.resolve('./beside.js') + ' ' + import.meta.resolve('https://other.test/x.js');
window.failures = ['nothing', 'gone', 'lib/../../escape.js'].map(function (s) {
    try { import.meta.resolve(s); return 'resolved'; } catch (e) { return e.name; }
}).join('|');
import('lit').then(function (m) { window.dynamic = m.name; });
</script></body>)HTML");
    page.module("https://example.test/lib/v2/lit.js", "export const name = 'lit v2';");
    page.module("https://example.test/lib/v3/lit.js", "export const name = 'lit v3';");
    page.module("https://example.test/lib/v2/util.js", "export const name = 'util';");
    page.module("https://example.test/lib/v2/dep.js", "export const name = 'plain dep';");
    page.module("https://example.test/lib/v2/dep-scoped.js", "export const name = 'scoped dep';");
    page.module("https://example.test/lib/v2/extra.js", "export const name = 'extra';");
    page.module("https://example.test/app/inner.js", "import { name } from 'dep'; export const got = name; export const where = import.meta.resolve('dep');");
    page.load();
    while (page.realm->run_pending()) { }
    CHECK_EQ(page.string("out"), "lit v2|util|plain dep|scoped dep|https://example.test/lib/v2/dep-scoped.js|extra");
    CHECK_EQ(page.string("resolved"), "https://example.test/lib/v2/lit.js https://example.test/dir/beside.js https://other.test/x.js");
    CHECK_EQ(page.string("failures"), "TypeError|TypeError|TypeError");
    CHECK_EQ(page.string("dynamic"), "lit v2");
    CHECK(page.boolean("HTMLScriptElement.supports('importmap') && HTMLScriptElement.supports('module')"
                       " && HTMLScriptElement.supports('classic') && !HTMLScriptElement.supports('speculationrules')"));
    // The null address and the rule a later map repeats are warnings.
    CHECK(page.console.find("error:") == std::string::npos);
    CHECK(page.console.find("warn:the import map's address for 'gone' is not a string") != std::string::npos);
    CHECK(page.console.find("warn:an import map's rule for 'lit' is ignored: an earlier map has one") != std::string::npos);

    // A map that is not a JSON object is an error on the console and names
    // nothing; one with a src is not fetched, and its element is told.
    Page broken(R"HTML(<!DOCTYPE html><head><script type="importmap">[1, 2]</script>
<script type="importmap" src="/map.json" onerror="window.external = 'error event'"></script></head>
<body><script type="module">import('lit').then(function () { window.bare = 'resolved'; }, function (e) { window.bare = e.name; });</script></body>)HTML");
    broken.load();
    while (broken.realm->run_pending()) { }
    CHECK_EQ(broken.string("bare"), "TypeError");
    CHECK_EQ(broken.string("external"), "error event");
    CHECK(broken.console.find("error:the import map could not be read: TypeError: an import map is a JSON object") != std::string::npos);
    CHECK(broken.fetched.empty());
}

// An external script a script inserts never runs inside the insertion
// (HTML §4.12.1.1): the inserting script goes on first, and can still give
// it a load handler. The window's load waits for it.
void test_an_inserted_script_runs_after_the_script_that_inserted_it()
{
    Page page(R"HTML(<!DOCTYPE html><body><script>
        var out = [];
        var s = document.createElement('script');
        s.src = 'https://example.test/late.js';
        document.body.appendChild(s);
        out.push('inserted');
        s.onload = function () { out.push('load handler'); };
        window.addEventListener('load', function () { out.push('window load'); });
        document.addEventListener('DOMContentLoaded', function () {
            var d = document.createElement('script');
            d.src = 'https://example.test/at-end.js';
            document.body.appendChild(d);
            out.push('content loaded');
        });
    </script><script>out.push('next parser script');</script></body>)HTML");
    page.scripts["https://example.test/late.js"] = "out.push('late ran');";
    page.scripts["https://example.test/at-end.js"] = "out.push('at-end ran');";
    page.load();
    CHECK_EQ(page.string("out.join('|')"), "inserted|late ran|load handler|next parser script|content loaded|at-end ran|window load");
    // After the parse, the same from a task: nothing runs until the
    // inserting script has ended.
    page.scripts["https://example.test/later.js"] = "out.push('later ran');";
    page.eval("out = []; var t = document.createElement('script'); t.src = 'https://example.test/later.js';"
              " document.body.appendChild(t); out.push('inserted'); t.addEventListener('load', function () { out.push('load listener'); });");
    CHECK_EQ(page.string("out.join('|')"), "inserted");
    while (page.realm->run_pending()) { }
    CHECK_EQ(page.string("out.join('|')"), "inserted|later ran|load listener");
    // One that cannot be had fires error, in its turn as well.
    page.eval("out = []; var u = document.createElement('script'); u.src = 'https://example.test/missing.js';"
              " document.body.appendChild(u); u.onerror = function () { out.push('error handler'); }; out.push('inserted');");
    while (page.realm->run_pending()) { }
    CHECK_EQ(page.string("out.join('|')"), "inserted|error handler");
}

// Shadow trees as a script makes and reads them (DOM §4.8, §4.2.2): the
// root attachShadow gives, the slots and what each takes, the roots a node
// answers with, and what a tree hides from the document around it.
void test_shadow_trees()
{
    Page page("<!DOCTYPE html><body><div id=host><span slot=a id=l1>one</span>plain<b id=l2>two</b></div></body>");
    page.load();
    page.eval("var host = document.getElementById('host'); var root = host.attachShadow({ mode: 'open' });");
    CHECK_EQ(page.string("[root instanceof ShadowRoot, root instanceof DocumentFragment, root.mode, root.host === host, host.shadowRoot === root,"
                         " root.nodeType, root.nodeName, String(root), root.parentNode, root.delegatesFocus, root.slotAssignment].join('|')"),
        "true|true|open|true|true|11|#document-fragment|[object ShadowRoot]||false|named");
    // One root an element, and only the elements that may have one.
    CHECK(page.throws("host.attachShadow({ mode: 'open' })").starts_with("NotSupportedError"));
    CHECK(page.throws("document.createElement('img').attachShadow({ mode: 'open' })").starts_with("NotSupportedError"));
    CHECK(page.throws("document.createElement('div').attachShadow({})").starts_with("TypeError"));
    CHECK(page.throws("document.createElement('div').attachShadow({ mode: 'ajar' })").starts_with("TypeError"));
    CHECK(page.boolean("document.createElement('my-own').attachShadow({ mode: 'closed' }) instanceof ShadowRoot"));
    // The tree's markup, and the slots: by name, the default one, and text.
    page.eval("root.innerHTML = '<p id=p>shadow <slot name=a id=sa></slot> and <slot id=sd>fallback</slot></p>';"
              " var sa = root.getElementById('sa'), sd = root.getElementById('sd'), p = root.getElementById('p');"
              " var l1 = document.getElementById('l1'), l2 = document.getElementById('l2');");
    CHECK_EQ(page.string("root.innerHTML"), "<p id=\"p\">shadow <slot name=\"a\" id=\"sa\"></slot> and <slot id=\"sd\">fallback</slot></p>");
    CHECK_EQ(page.string("[sa.assignedNodes().length, sa.assignedElements()[0].id, sd.assignedNodes().map(function (n) { return n.nodeName; }).join(','),"
                         " sd.assignedElements().length, l1.assignedSlot === sa, l2.assignedSlot === sd, host.firstChild.nextSibling.assignedSlot === sd].join('|')"),
        "1|l1|#text,B|1|true|true|true");
    // The tree is its own: the document does not see into it.
    CHECK_EQ(page.string("[p.getRootNode() === root, p.getRootNode({ composed: true }) === document, p.isConnected, root.isConnected,"
                         " document.getElementById('p'), document.querySelector('#p'), root.querySelector('#p') === p, p.parentNode === root,"
                         " root.firstChild === p, host.childNodes.length, host.innerHTML.indexOf('shadow')].join('|')"),
        "true|true|true|true|||true|true|true|3|-1");
    // A slot attribute, and a slot's name, move a child at once.
    CHECK_EQ(page.string("l2.slot = 'a'; var first = sa.assignedElements().map(function (e) { return e.id; }).join(',') + '/' + sd.assignedNodes().length;"
                         " sd.name = 'a'; sa.name = ''; var second = sa.assignedNodes().length + '/' + sd.assignedElements().length;"
                         " sd.removeAttribute('name'); sa.name = 'a'; l2.removeAttribute('slot'); first + ' ' + second"),
        "l1,l2/1 1/2");
    // A flattened answer follows a slot handed to another tree's slot.
    page.eval("var inner = document.createElement('div'); p.appendChild(inner); inner.appendChild(sd);"
              " var deep = inner.attachShadow({ mode: 'open' }); deep.innerHTML = '<slot id=through></slot>';");
    CHECK_EQ(page.string("var through = deep.getElementById('through'); [through.assignedNodes().length, through.assignedNodes()[0] === sd,"
                         " through.assignedNodes({ flatten: true }).map(function (n) { return n.nodeName; }).join(','), sd.assignedSlot === through].join('|')"),
        "1|true|#text,B|true");
    // A closed tree is its maker's alone.
    CHECK_EQ(page.string("var h2 = document.createElement('div'); var sealed = h2.attachShadow({ mode: 'closed' }); sealed.innerHTML = '<slot></slot>';"
                         " var c = h2.appendChild(document.createElement('u'));"
                         " [h2.shadowRoot, sealed.mode, c.assignedSlot, sealed.firstChild.assignedNodes()[0] === c].join('|')"),
        "|closed||true");
    // Slots assigned by hand.
    CHECK_EQ(page.string("var h3 = document.createElement('div'); var manual = h3.attachShadow({ mode: 'open', slotAssignment: 'manual' });"
                         " manual.innerHTML = '<slot id=s1></slot><slot id=s2></slot>'; var a = h3.appendChild(document.createElement('a')), b = h3.appendChild(document.createElement('b'));"
                         " var s1 = manual.firstChild, s2 = manual.lastChild; var before = s1.assignedNodes().length; s2.assign(b, a); s1.assign(a);"
                         " [before, s1.assignedNodes().map(function (n) { return n.nodeName; }), s2.assignedNodes().map(function (n) { return n.nodeName; }), a.assignedSlot.id, manual.slotAssignment].join('|')"),
        "0|A|B|s1|manual");
    // A clonable root goes with its host's clone, whole; any other does not, and no root is cloned alone.
    CHECK_EQ(page.string("var h4 = document.createElement('div'); h4.attachShadow({ mode: 'open', clonable: true }).innerHTML = '<em>x</em>';"
                         " var copy = h4.cloneNode(false); var h5 = document.createElement('div'); h5.attachShadow({ mode: 'open' });"
                         " [copy.shadowRoot.innerHTML, copy.shadowRoot !== h4.shadowRoot, h5.cloneNode(true).shadowRoot].join('|')"),
        "<em>x</em>|true|");
    CHECK(page.throws("h4.shadowRoot.cloneNode(true)").starts_with("NotSupportedError"));
    CHECK(page.throws("document.importNode(h4.shadowRoot)").starts_with("NotSupportedError"));
    CHECK(page.throws("document.adoptNode(h4.shadowRoot)").starts_with("HierarchyRequestError"));
    // A node may not go inside what it holds, through a shadow root either.
    CHECK(page.throws("root.appendChild(host)").starts_with("HierarchyRequestError"));
    // What a script put on an element inside a tree stays on it while the
    // tree is in the page, though nothing else holds the element's object
    // (a collection runs at every allocation here).
    page.eval("root.appendChild(document.createElement('q')).mark = 7; for (var i = 0; i < 50; ++i) ({ filler: [i] });");
    CHECK_EQ(page.number("root.lastChild.mark"), 7);
    CHECK_EQ(page.console, "");
    // focus and blur are composed (UI Events §5.2): they do not bubble, and
    // still reach the host of the shadow tree the field is in — at the host
    // as its own target — and a capturing listener on the document, where
    // a component listening on itself hears the field inside it.
    {
        Page focus("<!DOCTYPE html><body><div id=h></div><input id=other></body>");
        focus.load();
        focus.eval("var log = []; var h = document.getElementById('h'); var r = h.attachShadow({ mode: 'open' }); r.innerHTML = '<input id=inner>';"
                   "var inner = r.getElementById('inner');"
                   "['focus', 'blur', 'focusin', 'focusout'].forEach(function (t) {"
                   "  h.addEventListener(t, function (e) { log.push('host ' + t + ' ' + e.eventPhase + ' ' + e.target.id + ' ' + e.composed + ' ' + e.bubbles); });"
                   "  document.addEventListener(t, function (e) { log.push('doc ' + t + ' ' + e.target.id); }, true);"
                   "  document.addEventListener(t, function (e) { log.push('doc-bubble ' + t); });"
                   "});"
                   "inner.focus(); log.push('--'); document.getElementById('other').focus();");
        CHECK_EQ(focus.string("log.join(', ')"),
            "doc focus h, host focus 2 h true false, doc focusin h, host focusin 2 h true true, doc-bubble focusin, --, "
            "doc blur h, host blur 2 h true false, doc focusout h, host focusout 2 h true true, doc-bubble focusout, "
            "doc focus other, doc focusin other, doc-bubble focusin");
    }
}

// An event's path through shadow trees (DOM §2.9): a listener outside a
// tree is told the host, not the node inside; an event that is not composed
// stops at its tree's root; composedPath() hides a closed tree; slotchange
// is told when the observers are.
void test_events_through_shadow_trees()
{
    Page page("<!DOCTYPE html><body><div id=host><span slot=a id=l1>one</span></div></body>");
    page.load();
    page.eval(R"JS(
        var host = document.getElementById('host'), l1 = document.getElementById('l1');
        var root = host.attachShadow({ mode: 'open' });
        root.innerHTML = '<p id=p><slot name=a id=sa></slot><slot id=sd></slot></p>';
        var p = root.getElementById('p'), sa = root.getElementById('sa'), sd = root.getElementById('sd');
        var log = [];
        function name(t) { return t === p ? 'p' : t === host ? 'host' : t === root ? 'root' : t === l1 ? 'l1' : t === sa ? 'sa' : t && t.nodeName; }
        [['p', p], ['root', root], ['host', host], ['body', document.body], ['window', window]].forEach(function (pair) {
            pair[1].addEventListener('ping', function (e) { log.push(pair[0] + ':' + name(e.target) + ':' + e.eventPhase + ':' + e.composedPath().length); });
        });
        p.dispatchEvent(new CustomEvent('ping', { bubbles: true, composed: true }));
        var composed = log.join(' ');
        log = [];
        var plain = new CustomEvent('ping', { bubbles: true });
        p.dispatchEvent(plain);
        var uncomposed = log.join(' ') + ' then ' + name(plain.target);
        log = [];
        sa.addEventListener('poke', function (e) { log.push('slot:' + name(e.target)); });
        p.addEventListener('poke', function (e) { log.push('p:' + name(e.target)); });
        host.addEventListener('poke', function (e) { log.push('host:' + name(e.target) + ':' + e.eventPhase); });
        l1.dispatchEvent(new Event('poke', { bubbles: true }));
        var slotted = log.join(' ');
    )JS");
    // Inside the tree the target is the node; the host and everything above it see the host, at the target phase there.
    CHECK_EQ(page.string("composed"), "p:p:2:7 root:p:3:7 host:host:2:7 body:host:3:7 window:host:3:7");
    // Not composed: it never leaves the tree, and what began inside is not left on the event.
    CHECK_EQ(page.string("uncomposed"), "p:p:2:2 root:p:3:2 then null");
    // A slotted node's event goes up through its slot and the tree, then the host.
    CHECK_EQ(page.string("slotted"), "slot:l1 p:l1 host:l1:3");
    // A closed tree is left out of the path for a listener outside it.
    page.eval(R"JS(
        var h2 = document.body.appendChild(document.createElement('div'));
        var sealed = h2.attachShadow({ mode: 'closed' });
        sealed.innerHTML = '<b></b>';
        var seen = [];
        sealed.firstChild.addEventListener('ping', function (e) { seen.push('inside ' + e.composedPath().length); });
        h2.addEventListener('ping', function (e) { seen.push('outside ' + e.composedPath().length + ' ' + (e.composedPath()[0] === h2)); });
        sealed.firstChild.dispatchEvent(new Event('ping', { bubbles: true, composed: true }));
    )JS");
    CHECK_EQ(page.string("seen.join('|')"), "inside 7|outside 5 true");
    // A related target inside the same tree as the target, seen from outside, is the target: nothing is dispatched there.
    page.eval(R"JS(
        var related = [];
        var from = sealed.firstChild, to = sealed.appendChild(document.createElement('i'));
        to.addEventListener('mouseover', function (e) { related.push('inside ' + (e.relatedTarget === from)); });
        h2.addEventListener('mouseover', function (e) { related.push('outside'); });
        to.dispatchEvent(new MouseEvent('mouseover', { bubbles: true, composed: true, relatedTarget: from }));
    )JS");
    CHECK_EQ(page.string("related.join('|')"), "inside true");
    // slotchange: one event a slot, at the next microtask checkpoint, bubbling to the root.
    page.eval(R"JS(
        var changes = [];
        sd.addEventListener('slotchange', function () { changes.push('sd ' + sd.assignedNodes().length); });
        root.addEventListener('slotchange', function (e) { changes.push('root sees ' + e.target.id); });
        host.appendChild(document.createElement('i'));
        host.appendChild(document.createElement('i'));
        l1.slot = '';
        var before = changes.length;
    )JS");
    CHECK_EQ(page.number("before"), 0);
    CHECK_EQ(page.string("changes.join(', ')"), "sd 3, root sees sd, root sees sa");
    CHECK_EQ(page.console, "");
}

// Moving a connected custom element is removing it and inserting it again
// (DOM §4.2.3 "insert": a node with a parent is removed first): its
// disconnectedCallback, then its connectedCallback, for it and for a custom
// element inside what is moved. A component that renders on connect and
// clears on disconnect does not render twice.
void test_moving_a_custom_element_disconnects_it()
{
    Page page("<!DOCTYPE html><body><div id=a></div><div id=b></div></body>");
    page.load();
    page.eval(R"JS(
        var log = [];
        customElements.define('x-moved', class extends HTMLElement {
            connectedCallback() { log.push('c:' + this.id + ':' + this.parentNode.id); }
            disconnectedCallback() { log.push('d:' + this.id); }
        });
        var m = document.createElement('x-moved'); m.id = 'm';
        var inner = document.createElement('x-moved'); inner.id = 'i';
        var holder = document.createElement('span'); holder.id = 'h'; holder.appendChild(inner);
        document.getElementById('a').appendChild(m);
        document.getElementById('a').appendChild(holder);
        document.getElementById('b').appendChild(m);
        document.getElementById('b').insertBefore(holder, m);
        var detached = document.createElement('div');
        detached.appendChild(m);
    )JS");
    CHECK_EQ(page.string("log.join(' ')"), "c:m:a c:i:h d:m c:m:b d:i c:i:h d:m");
    CHECK_EQ(page.console, "");
}

// ::slotted() takes the elements a slot holds once nested slots are
// flattened (css-scoping-1 §3.2.2): a slot given to a slot further in is
// replaced by what it holds, so the rules reach those and never the slot
// itself, which keeps the box it had (none: display: contents).
void test_slotted_rules_skip_a_nested_slot()
{
    LaidOutPage laid("<!DOCTYPE html><body><div id=outer><ul id=list><li>a</li></ul></div></body>");
    Page& page = *laid.page;
    page.eval(R"JS(
        var outer = document.getElementById('outer'), list = document.getElementById('list');
        var o = outer.attachShadow({ mode: 'open' });
        o.innerHTML = '<div id=ih><slot id=mid></slot></div>';
        var mid = o.getElementById('mid');
        o.getElementById('ih').attachShadow({ mode: 'open' }).innerHTML
            = '<style>::slotted(*) { display: grid; margin-left: 5px }</style><slot></slot>';
        function seen(e) { var s = getComputedStyle(e); return s.display + ' ' + s.marginLeft; }
    )JS");
    CHECK_EQ(page.string("seen(mid) + ', ' + seen(list)"), "contents 0px, grid 5px");
    CHECK_EQ(page.console, "");
}

// A shadow root the parser makes from a template (HTML §13.2.6.4.4), where
// it does and where a template stays one, and the markup that writes one
// back (getHTML) or reads one in (setHTMLUnsafe, parseHTMLUnsafe).
void test_declarative_shadow_roots()
{
    Page page(R"HTML(<!DOCTYPE html><body>
<div id=h1><template shadowrootmode="open" shadowrootclonable shadowrootserializable><b>in shadow</b><slot></slot></template><i>light</i></div>
<div id=h2><template shadowrootmode="closed">closed tree</template></div>
<div id=h3><template shadowrootmode="bogus">stays a template</template></div>
</body>)HTML");
    page.load();
    page.eval("var h1 = document.getElementById('h1'), h2 = document.getElementById('h2'), h3 = document.getElementById('h3');");
    CHECK_EQ(page.string("[h1.shadowRoot.innerHTML, h1.innerHTML, h1.shadowRoot.clonable, h1.shadowRoot.serializable, h1.shadowRoot.mode,"
                         " h1.querySelector('template'), h1.shadowRoot.querySelector('slot').assignedNodes().length].join(' | ')"),
        "<b>in shadow</b><slot></slot> | <i>light</i> | true | true | open |  | 1");
    CHECK_EQ(page.string("[h2.shadowRoot, h2.innerHTML, h2.childNodes.length].join(' | ')"), " |  | 0");
    CHECK_EQ(page.string("[h3.shadowRoot, h3.firstChild.nodeName, h3.firstChild.content.textContent].join(' | ')"), " | TEMPLATE | stays a template");
    // The element's own script takes the declarative root over, emptied.
    CHECK_EQ(page.string("var taken = h1.attachShadow({ mode: 'open' }); (taken === h1.shadowRoot) + ' ' + taken.childNodes.length"), "true 0");
    CHECK(page.throws("h1.attachShadow({ mode: 'open' })").starts_with("NotSupportedError"));
    // innerHTML makes none; setHTMLUnsafe does, on the element itself too.
    CHECK_EQ(page.string("var d = document.createElement('div'); d.innerHTML = '<div><template shadowrootmode=open>x</template></div>';"
                         " d.firstChild.shadowRoot + ' ' + d.innerHTML"),
        "null <div><template shadowrootmode=\"open\">x</template></div>");
    CHECK_EQ(page.string("d.setHTMLUnsafe('<div><template shadowrootmode=open shadowrootserializable>x<slot></slot></template>y</div>');"
                         " [d.firstChild.shadowRoot.innerHTML, d.innerHTML, d.getHTML({ serializableShadowRoots: true }),"
                         " d.firstChild.getHTML({ shadowRoots: [d.firstChild.shadowRoot] }), d.getHTML()].join(' | ')"),
        "x<slot></slot> | <div>y</div> | <div><template shadowrootmode=\"open\" shadowrootserializable=\"\">x<slot></slot></template>y</div>"
        " | <template shadowrootmode=\"open\" shadowrootserializable=\"\">x<slot></slot></template>y | <div>y</div>");
    CHECK_EQ(page.string("var e = document.createElement('div'); e.setHTMLUnsafe('<template shadowrootmode=open>mine</template>after');"
                         " e.shadowRoot.innerHTML + ' | ' + e.innerHTML"),
        "mine | after");
    CHECK_EQ(page.string("var made = Document.parseHTMLUnsafe('<div id=x><template shadowrootmode=open>p</template></div>');"
                         " var parsed = new DOMParser().parseFromString('<div id=x><template shadowrootmode=open>p</template></div>', 'text/html');"
                         " made.getElementById('x').shadowRoot.innerHTML + ' | ' + parsed.getElementById('x').shadowRoot"),
        "p | null");
    CHECK_EQ(page.string("var t = document.createElement('template'); t.shadowRootMode = 'OPEN'; t.shadowRootClonable = true; t.outerHTML + ' ' + t.shadowRootMode"),
        "<template shadowrootmode=\"OPEN\" shadowrootclonable=\"\"></template> open");
    CHECK_EQ(page.console, "");
}

// A custom element the page defined before the parser came to it is made
// one as the parser inserts it (HTML §13.2.6.1): its constructor runs with
// no attributes and no children on it, then the attributes are told, then
// it is connected — all before the next token. One inside a shadow tree is
// connected when its host is, and one in a template's contents is left
// alone.
void test_the_parser_makes_custom_elements()
{
    Page page(R"HTML(<!DOCTYPE html><head><script>
        var log = [];
        customElements.define('x-early', class extends HTMLElement {
            constructor() { super(); log.push('made ' + this.attributes.length + ' ' + this.childNodes.length); }
            connectedCallback() { log.push('connected ' + this.id + ' ' + this.childNodes.length + ' ' + (this.nextSibling === null)); }
            attributeChangedCallback(n, o, v) { log.push('attribute ' + n + '=' + v + ' was ' + o); }
            static get observedAttributes() { return ['data-x']; }
        });
    </script></head><body>
<x-early id=a data-x=1>child</x-early><p>after</p>
<template><x-early id=inert></x-early></template>
<script>
    var parsed = log.join('|');
    log = [];
    customElements.define('x-inner', class extends HTMLElement {
        connectedCallback() { log.push('inner connected ' + this.isConnected + ' ' + (this.getRootNode() instanceof ShadowRoot)); }
        disconnectedCallback() { log.push('inner disconnected'); }
    });
    customElements.define('x-outer', class extends HTMLElement {
        constructor() { super(); this.attachShadow({ mode: 'open' }).innerHTML = '<x-inner></x-inner>'; }
        connectedCallback() { log.push('outer connected'); }
    });
    var outer = document.createElement('x-outer');
    log.push('made');
    document.body.appendChild(outer);
    outer.remove();
</script></body>)HTML");
    page.load();
    CHECK_EQ(page.string("parsed"), "made 0 0|attribute data-x=1 was null|connected a 0 true");
    CHECK_EQ(page.string("document.getElementById('a').textContent"), "child");
    CHECK_EQ(page.string("log.join('|')"), "made|outer connected|inner connected true true|inner disconnected");
    // disabledFeatures turns attachShadow off for the class's elements.
    CHECK(page.throws("customElements.define('x-plain', class extends HTMLElement { static get disabledFeatures() { return ['shadow']; } });"
                      " document.createElement('x-plain').attachShadow({ mode: 'open' })")
            .starts_with("NotSupportedError"));
    CHECK_EQ(page.console, "");
}

// XMLSerializer (DOM Parsing and Serialization §3.2): every element closed,
// its namespace declared where it changes, values escaped for XML.
void test_the_xml_serializer()
{
    Page page("<!DOCTYPE html><body></body>");
    page.load();
    CHECK_EQ(page.string("var f = document.createDocumentFragment(); var d = document.createElement('div'); d.className = 'a\"b';"
                         " d.innerHTML = 'x &amp; y<br><img src=\"a.png\"><svg viewBox=\"0 0 1 1\"><use xlink:href=\"#a\"/><path d=\"M0 0\"></path></svg><p></p>';"
                         " f.appendChild(d); f.appendChild(document.createTextNode('<t>')); new XMLSerializer().serializeToString(f)"),
        "<div xmlns=\"http://www.w3.org/1999/xhtml\" class=\"a&quot;b\">x &amp; y<br /><img src=\"a.png\" />"
        "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 1 1\"><use xmlns:xlink=\"http://www.w3.org/1999/xlink\" xlink:href=\"#a\"/><path d=\"M0 0\"/></svg>"
        "<p></p></div>&lt;t&gt;");
    CHECK_EQ(page.string("new XMLSerializer().serializeToString(document.createComment('c')) + new XMLSerializer().serializeToString(document.createProcessingInstruction('go', 'now'))"),
        "<!--c--><?go now?>");
    CHECK(page.throws("new XMLSerializer().serializeToString('text')").starts_with("TypeError"));
    CHECK(page.boolean("(function () { class S extends XMLSerializer {} return new S() instanceof S; })()"));
    CHECK_EQ(page.console, "");
}

// The cue interfaces a player's caption code builds (HTML §4.8.11.11.4,
// WebVTT §6): a VTTCue's settings with their rules, and its text as nodes.
void test_text_track_cues()
{
    Page page("<!DOCTYPE html><body></body>");
    page.load();
    page.eval("var c = new VTTCue(1, 2.5, '<v.loud Mary>Hi &amp; <i>bye</i> <00:01.500>now');");
    CHECK(page.boolean("c instanceof TextTrackCue && c instanceof EventTarget"));
    CHECK_EQ(page.string("[c.startTime, c.endTime, c.id, c.pauseOnExit, c.track].join('|')"), "1|2.5||false|");
    CHECK_EQ(page.string("[c.vertical, c.snapToLines, c.line, c.lineAlign, c.position, c.positionAlign, c.size, c.align, c.region].join('|')"),
        "|true|auto|start|auto|auto|100|center|");
    // An enumeration keeps what it had when given a word it does not have.
    CHECK_EQ(page.string("c.align = 'bogus'; c.vertical = 'rl'; c.vertical = 'up'; c.align + ' ' + c.vertical"), "center rl");
    CHECK_EQ(page.string("c.line = 3; c.position = 30; c.size = 50; [c.line, c.position, c.size].join('|')"), "3|30|50");
    CHECK_EQ(page.string("c.line = 'auto'; c.position = 'auto'; c.line + ' ' + c.position"), "auto auto");
    CHECK_EQ(page.throws("c.size = 101"), "IndexSizeError: The value provided is outside the range [0, 100].");
    CHECK_EQ(page.throws("c.position = -1"), "IndexSizeError: The value provided is outside the range [0, 100].");
    CHECK(page.boolean("(function () { try { new VTTCue(0, 1); return false; } catch (e) { return e instanceof TypeError; } })()"));
    CHECK(page.boolean("(function () { try { c.startTime = Infinity; return false; } catch (e) { return e instanceof TypeError; } })()"));
    CHECK(page.boolean("c.endTime = Infinity, c.endTime === Infinity"));
    CHECK_EQ(page.string("var d = document.createElement('div'); d.appendChild(c.getCueAsHTML()); d.innerHTML"),
        "<span class=\"loud\" title=\"Mary\">Hi &amp; <i>bye</i> <?timestamp 00:00:01.500>now</span>");
    CHECK_EQ(page.string("var r = new VTTRegion(); r.scroll = 'up'; r.scroll = 'sideways'; c.region = r;"
                         " [r.width, r.lines, r.regionAnchorX, r.regionAnchorY, r.viewportAnchorX, r.viewportAnchorY, r.scroll, c.region === r].join('|')"),
        "100|3|0|100|0|100|up|true");
    CHECK_EQ(page.console, "");
}

// The Audio constructor (HTML §4.8.11) makes a preload="auto" element off
// the tree, its src content attribute set only when a caller gave one.
void test_the_audio_constructor()
{
    Page page("<!DOCTYPE html><body></body>");
    page.load();
    page.eval("var a = new Audio(); var b = new Audio('clip.mp3');");
    CHECK_EQ(page.string("a.tagName"), std::string("AUDIO"));
    CHECK_EQ(page.string("a.getAttribute('preload')"), std::string("auto"));
    CHECK(page.boolean("!a.hasAttribute('src')"));
    CHECK(page.boolean("a instanceof HTMLAudioElement && a instanceof HTMLMediaElement"));
    CHECK(page.boolean("Object.getPrototypeOf(a) === Audio.prototype"));
    CHECK_EQ(page.string("b.getAttribute('src')"), std::string("clip.mp3"));
    CHECK(page.boolean("typeof a.play === 'function' && typeof a.pause === 'function'"));
    CHECK(page.boolean("(function () { try { Audio(); return false; } catch (e) { return e instanceof TypeError; } })()"));
    CHECK_EQ(page.console, std::string(""));
}

// What the platform says is a promise is one, settled the way the engine can
// honestly settle it — never `undefined`, which a page calls .then() on.
void test_interfaces_that_promise()
{
    Page page("<!DOCTYPE html><body><p>x</p></body>");
    page.load();
    page.eval(R"JS(
        var out = [];
        function hex(buffer) { return Array.prototype.map.call(new Uint8Array(buffer), function (b) { return ('0' + b.toString(16)).slice(-2); }).join(''); }
        document.hasStorageAccess().then(function (v) { out.push('has ' + v); });
        document.requestStorageAccess().then(function (v) { out.push('request ' + v); });
        document.fonts.ready.then(function (f) { out.push('fonts ' + typeof f.check); });
        document.fonts.load('12px serif').then(function (faces) { out.push('load ' + faces.length); });
        document.createElement('video').play().catch(function (e) { out.push('play ' + e.name); });
        new Image().decode().catch(function (e) { out.push('decode ' + e.name); });
        document.exitFullscreen().catch(function (e) { out.push('exit ' + e.name); }); // nothing is full screen
        document.body.requestFullscreen().catch(function (e) { out.push('full ' + e.name); });
        out.push('when ' + (customElements.whenDefined('x-y') instanceof Promise));
        crypto.subtle.digest('SHA-256', new TextEncoder().encode('abc')).then(function (b) { out.push(hex(b)); });
        crypto.subtle.digest({ name: 'sha-512' }, new Uint8Array(0)).then(function (b) { out.push('512 ' + b.byteLength + ' ' + (b instanceof ArrayBuffer)); });
        crypto.subtle.digest('SHA-384', new Uint8Array([1, 2, 3]).buffer).then(function (b) { out.push('384 ' + b.byteLength); });
        crypto.subtle.digest('SHA-1', new Uint8Array(0)).then(function (b) { out.push('sha1 ' + hex(b)); });
        crypto.subtle.digest('MD5', new Uint8Array(0)).catch(function (e) { out.push('md5 ' + e.name); });
        crypto.subtle.digest('SHA-256', 'not bytes').catch(function (e) { out.push('bytes ' + e.name); });
        crypto.subtle.sign().catch(function (e) { out.push('sign ' + e.name); });
    )JS");
    // play() on an element with no source is answered by the resource
    // selection, which runs a task later: the last to settle.
    for (int i = 0; i < 100 && page.realm->run_pending(); ++i) { }
    CHECK_EQ(page.string("out.join(' | ')"),
        std::string("when true | has true | request undefined | fonts function | load 0 | decode EncodingError | exit TypeError"
                    " | full TypeError | ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad | 512 64 true | 384 48"
                    " | sha1 da39a3ee5e6b4b0d3255bfef95601890afd80709 | md5 NotSupportedError | bytes TypeError | sign TypeError | play NotSupportedError"));
    CHECK_EQ(page.console, std::string(""));
}

// The small things a page asks the document, the window and a signal for
// (a census of a video site's watch page named each): prerendering, the
// Picture-in-Picture members, the prefixed fullscreen names, a view
// transition, navigator.userActivation, AbortSignal.any, the
// PromiseRejectionEvent interface, an IDBVersionChangeEvent's data loss.
void test_the_small_things_a_page_asks_for()
{
    auto page = loaded("<!DOCTYPE html><body><p id=p>x</p></body>");
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    CHECK(page->boolean("document.prerendering === false && 'onprerenderingchange' in document"));
    CHECK(page->boolean("document.pictureInPictureEnabled === false && document.pictureInPictureElement === null"));
    CHECK(page->boolean("document.webkitFullscreenElement === null && document.webkitCurrentFullScreenElement === null && document.webkitIsFullScreen === false"
                        " && document.webkitFullscreenEnabled === document.fullscreenEnabled && typeof document.webkitExitFullscreen === 'function'"
                        " && typeof document.webkitCancelFullScreen === 'function' && typeof document.body.webkitRequestFullscreen === 'function'"
                        " && typeof document.body.webkitRequestFullScreen === 'function' && document.body.webkitRequestFullscreen() === undefined"));
    CHECK(page->boolean("(function () { var v = document.createElement('video'); if (v.disablePictureInPicture !== false) return false;"
                        " v.disablePictureInPicture = true; return v.hasAttribute('disablepictureinpicture') && v.disablePictureInPicture && 'onenterpictureinpicture' in v; })()"));
    CHECK(page->boolean("navigator.userActivation instanceof UserActivation && navigator.userActivation === navigator.userActivation"
                        " && navigator.userActivation.isActive === false && navigator.userActivation.hasBeenActive === false"));
    CHECK(page->boolean("(function () { var e = new IDBVersionChangeEvent('x', { oldVersion: 1 }); return e.dataLoss === 'none' && e.dataLossMessage === ''; })()"));
    // A details element opened or closed fires toggle in a task of its own,
    // one task per element however many times it changed meanwhile, the
    // event saying the state before the first change and the state now.
    CHECK(page->boolean("(function () { var e = new ToggleEvent('t', { oldState: 'a', newState: 'b' }); return e.oldState === 'a' && e.newState === 'b' && new ToggleEvent('t').oldState === '' && e instanceof Event; })()"));
    page->eval(R"JS(
        var out = [];
        var d = document.createElement('details');
        document.body.appendChild(d);
        d.addEventListener('toggle', function (e) { out.push(e.oldState + '>' + e.newState + ' ' + (e instanceof ToggleEvent) + ' ' + e.isTrusted + ' ' + e.bubbles); });
        d.setAttribute('open', '');
        d.setAttribute('open', 'still');
    )JS");
    CHECK_EQ(page->string("out.join(' | ')"), "");
    pump();
    CHECK_EQ(page->string("out.join(' | ')"), "closed>open true true false");
    page->eval("d.removeAttribute('open'); d.setAttribute('open', '');");
    pump();
    CHECK_EQ(page->string("out.join(' | ')"), "closed>open true true false | open>open true true false");
    page->eval("d.removeAttribute('open');");
    pump();
    CHECK_EQ(page->string("out.join(' | ')"), "closed>open true true false | open>open true true false | open>closed true true false");
    // Popovers (HTML §6.12): beforetoggle at once, cancelable on the way
    // open; toggle in a task, coalesced; :popover-open; an auto popover
    // closes the open ones that are not its ancestors and takes its own
    // descendants down with it; a manual one is left alone; removal and a
    // changed popover attribute close it; a popovertarget button toggles.
    page->eval(R"JS(
        var pops = [];
        document.body.insertAdjacentHTML('beforeend', '<div id=pa popover>A</div><div id=pb popover>B<div id=pc popover>C</div></div>'
            + '<div id=pm popover=manual>M</div><button id=pt popovertarget=pm>t</button><div id=plain></div>');
        var pa = document.getElementById('pa'), pb = document.getElementById('pb'), pc = document.getElementById('pc'),
            pm = document.getElementById('pm'), pt = document.getElementById('pt'), plain = document.getElementById('plain');
        ['pa', 'pb', 'pc', 'pm'].forEach(function (id) {
            var el = document.getElementById(id);
            el.addEventListener('beforetoggle', function (e) { pops.push('bt ' + id + ' ' + e.oldState + '>' + e.newState + (e.cancelable ? ' c' : '')); });
            el.addEventListener('toggle', function (e) { pops.push('t ' + id + ' ' + e.oldState + '>' + e.newState); });
        });
    )JS");
    CHECK_EQ(page->string("[pa.matches(':popover-open'), pa.popover, pm.popover, plain.popover, (pm.popover = 'bogus', pm.popover)].join()"),
        "false,auto,manual,,manual");
    page->eval("pm.popover = 'manual';");
    page->eval("pa.showPopover(); pb.showPopover(); pc.showPopover(); pm.showPopover();");
    CHECK_EQ(page->string("pops.join(' | ')"), "bt pa closed>open c | bt pb closed>open c | bt pa open>closed | bt pc closed>open c | bt pm closed>open c");
    CHECK_EQ(page->string("[pa, pb, pc, pm].map(function (e) { return e.matches(':popover-open'); }).join()"), "false,true,true,true");
    pump();
    CHECK_EQ(page->string("pops.slice(5).join(' | ')"), "t pa closed>closed | t pb closed>open | t pc closed>open | t pm closed>open");
    page->eval("pops = []; pb.hidePopover();");
    CHECK_EQ(page->string("pops.join(' | ')"), "bt pc open>closed | bt pb open>closed");
    CHECK(page->boolean("!pc.matches(':popover-open') && pm.matches(':popover-open')"));
    CHECK(page->boolean("pm.togglePopover(true) === true && pm.togglePopover() === false && pm.togglePopover({ force: true }) === true"));
    page->eval("pops = []; pt.click();");
    CHECK(page->boolean("!pm.matches(':popover-open')"));
    page->eval("pt.click();");
    CHECK(page->boolean("pm.matches(':popover-open')"));
    page->eval("pops = []; pm.setAttribute('popover', 'auto');");
    CHECK(page->boolean("!pm.matches(':popover-open')"));
    CHECK_EQ(page->string("pops.join(' | ')"), "bt pm open>closed");
    page->eval("pa.addEventListener('beforetoggle', function (e) { if (e.newState === 'open') e.preventDefault(); }, { once: true }); pa.showPopover();");
    CHECK(page->boolean("!pa.matches(':popover-open')"));
    page->eval("pops = []; pa.showPopover(); pa.remove();");
    CHECK(page->boolean("!pa.matches(':popover-open')"));
    CHECK_EQ(page->string("pops.join(' | ')"), "bt pa closed>open c");
    CHECK(page->throws("plain.showPopover()").starts_with("NotSupportedError"));
    CHECK(page->throws("pa.showPopover()").starts_with("InvalidStateError"));
    CHECK(page->boolean("pa.hidePopover() === undefined && pb.hidePopover() === undefined"));
    // AbortSignal.any: a dependent signal follows its sources.
    CHECK(page->boolean("!AbortSignal.any([]).aborted && AbortSignal.any([]) instanceof AbortSignal"));
    CHECK(page->boolean("(function () { var s = AbortSignal.any([new AbortController().signal, AbortSignal.abort('r')]); return s.aborted && s.reason === 'r'; })()"));
    CHECK(page->boolean(R"JS((function () {
        var c1 = new AbortController(), c2 = new AbortController();
        var dep = AbortSignal.any([c1.signal, c2.signal]);
        var deep = AbortSignal.any([dep]);
        var fired = 0;
        dep.onabort = function (e) { fired += e.target === dep ? 1 : 100; };
        deep.addEventListener('abort', function () { fired += 10; });
        c2.abort('two');
        if (!(dep.aborted && dep.reason === 'two' && deep.aborted && deep.reason === 'two' && fired === 11)) return false;
        c1.abort('one');
        return dep.reason === 'two' && fired === 11;
    })())JS"));
    CHECK(page->throws("AbortSignal.any([1])").starts_with("TypeError"));
    CHECK(page->throws("AbortSignal.any()").starts_with("TypeError"));
    // PromiseRejectionEvent: the promise is required, and resolved to one.
    CHECK(page->boolean("(function () { var p = Promise.resolve(1); var e = new PromiseRejectionEvent('x', { promise: p, reason: 'why' });"
                        " return e.promise === p && e.reason === 'why' && !e.cancelable && e instanceof Event && e.type === 'x'; })()"));
    CHECK(page->boolean("new PromiseRejectionEvent('x', { promise: 5 }).promise instanceof Promise && new PromiseRejectionEvent('x', { promise: 5 }).reason === undefined"));
    CHECK(page->throws("new PromiseRejectionEvent('x', {})").starts_with("TypeError"));
    CHECK(page->throws("new PromiseRejectionEvent('x')").starts_with("TypeError"));
    // The promises: Picture-in-Picture refused, a view transition skipped
    // the way the standard skips one the engine cannot show, its callback
    // run in a task of its own and its promises settled in the order a
    // browser settles them.
    page->eval(R"JS(
        var out = [];
        document.exitPictureInPicture().catch(function (e) { out.push('exit ' + e.name); });
        document.createElement('video').requestPictureInPicture().catch(function (e) { out.push('pip ' + e.name); });
        var t = document.startViewTransition(function () { out.push('update'); return 'v'; });
        out.push('started ' + (t instanceof ViewTransition) + ' ' + (t.ready instanceof Promise) + ' ' + (t.updateCallbackDone instanceof Promise));
        t.updateCallbackDone.then(function (v) { out.push('done ' + v); });
        t.ready.catch(function (e) { out.push('ready ' + e.name); });
        t.finished.then(function () { out.push('finished'); });
        var t2 = document.startViewTransition({ update: function () { out.push('update2'); } });
        t2.ready.catch(function (e) { out.push('ready2 ' + e.name); });
        t2.updateCallbackDone.then(function () { out.push('done2'); });
        t2.finished.then(function () { out.push('finished2'); });
    )JS");
    CHECK_EQ(page->string("out.join(' | ')"), "started true true true | exit InvalidStateError | pip NotSupportedError | ready AbortError");
    pump();
    CHECK_EQ(page->string("out.join(' | ')"),
        "started true true true | exit InvalidStateError | pip NotSupportedError | ready AbortError | update | done undefined | finished"
        " | ready2 InvalidStateError | update2 | done2 | finished2");
    // A callback that throws rejects updateCallbackDone and finished alike;
    // skipTransition() on a transition already done changes nothing; no
    // callback at all is fine; anything else is a TypeError.
    page->eval(R"JS(
        out = [];
        var t3 = document.startViewTransition(function () { throw new RangeError('no'); });
        t3.updateCallbackDone.catch(function (e) { out.push('done3 ' + e.name); });
        t3.finished.catch(function (e) { out.push('finished3 ' + e.name); });
        t3.ready.catch(function (e) { out.push('ready3 ' + e.name); });
        t3.skipTransition();
        t3.skipTransition();
        var t4 = document.startViewTransition();
        t4.finished.then(function () { out.push('finished4'); });
    )JS");
    pump();
    CHECK_EQ(page->string("out.join(' | ')"), "ready3 AbortError | done3 RangeError | finished3 RangeError | finished4");
    CHECK(page->throws("document.startViewTransition(5)").starts_with("TypeError"));
    CHECK_EQ(page->console, std::string(""));
    // Sticky activation: a button pressed on the page, from the host.
    dom::Element* paragraph = static_cast<dom::Element*>(page->realm->node_of(page->eval("document.getElementById('p')").value));
    CHECK(paragraph != nullptr);
    bindings::Realm::MouseInit press;
    page->realm->dispatch_mouse_event(*paragraph, "mousemove", press);
    CHECK(page->boolean("navigator.userActivation.hasBeenActive === false"));
    page->realm->dispatch_mouse_event(*paragraph, "mousedown", press);
    CHECK(page->boolean("navigator.userActivation.hasBeenActive === true && navigator.userActivation.isActive === true"));
}

// A rejection no handler takes is an unhandledrejection event at the
// window, in a task after the checkpoint that left it so (HTML §8.1.7.3);
// canceled, nothing is printed; a handler coming to it after that is a
// rejectionhandled event. A handler that comes before the task is neither.
void test_rejections_are_events()
{
    auto page = loaded("<!DOCTYPE html><body></body>");
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    page->eval(R"JS(
        var seen = [];
        var p1, p2, p3;
        window.addEventListener('unhandledrejection', function (e) {
            seen.push('unhandled ' + e.reason + ' ' + (e instanceof PromiseRejectionEvent) + ' ' + e.cancelable + ' ' + e.isTrusted + ' '
                + (e.promise === p1 ? 'p1' : e.promise === p2 ? 'p2' : '?'));
            if (e.reason === 'take') e.preventDefault();
        });
        window.onrejectionhandled = function (e) { seen.push('handled ' + e.reason + ' ' + (e.promise === p2 ? 'p2' : e.promise === p1 ? 'p1' : '?') + ' ' + e.cancelable); };
        p1 = Promise.reject('take');
        p2 = Promise.reject('print');
        p3 = Promise.reject('early');
        p3.catch(function () {});
    )JS");
    CHECK_EQ(page->string("seen.join(' | ')"), "");
    CHECK_EQ(page->console, std::string(""));
    pump();
    CHECK_EQ(page->string("seen.join(' | ')"), "unhandled take true true true p1 | unhandled print true true true p2");
    CHECK_EQ(page->console, std::string("error:Uncaught (in promise) print|"));
    page->eval("p2.catch(function () {}); p1.then(null, function () {});");
    CHECK_EQ(page->number("seen.length"), 2);
    pump();
    CHECK_EQ(page->string("seen.join(' | ')"),
        "unhandled take true true true p1 | unhandled print true true true p2 | handled print p2 false | handled take p1 false");
    // A second handler on a promise already handled is no event.
    page->eval("p2.catch(function () {});");
    pump();
    CHECK_EQ(page->number("seen.length"), 4);
    CHECK_EQ(page->console, std::string("error:Uncaught (in promise) print|"));
}

// Trusted Types: the factory, its policies and the three trusted values,
// as a page under require-trusted-types-for uses them. (A real Chromium
// with only window.trustedTypes removed stops the watch page's video the
// way this engine did, 2026-10-01.)
void test_trusted_types()
{
    auto page = loaded("<!DOCTYPE html><body><div id=d></div></body>");
    CHECK(page->boolean("trustedTypes instanceof TrustedTypePolicyFactory && window.trustedTypes === trustedTypes && trustedTypes.defaultPolicy === null"
                        " && typeof TrustedHTML === 'function' && typeof TrustedScript === 'function' && typeof TrustedScriptURL === 'function'"));
    CHECK(page->boolean(R"JS((function () {
        var p = trustedTypes.createPolicy('p', { createHTML: function (s, extra) { return '<b>' + s + '</b>' + (extra || ''); }, createScriptURL: function (s) { return null; } });
        if (!(p instanceof TrustedTypePolicy) || p.name !== 'p') return false;
        var h = p.createHTML('x', '!');
        var u = p.createScriptURL('u');
        return h instanceof TrustedHTML && String(h) === '<b>x</b>!' && h.toJSON() === '<b>x</b>!' && 'a' + h === 'a<b>x</b>!'
            && trustedTypes.isHTML(h) && !trustedTypes.isScript(h) && !trustedTypes.isHTML('<b>x</b>!') && !trustedTypes.isHTML({})
            && u instanceof TrustedScriptURL && String(u) === '' && trustedTypes.isScriptURL(u)
            && (document.getElementById('d').innerHTML = h, document.getElementById('d').innerHTML === '<b>x</b>!');
    })())JS"));
    CHECK(page->throws("trustedTypes.createPolicy('q', {}).createScript('s')").starts_with("TypeError"));
    CHECK(page->throws("trustedTypes.createPolicy('q', { createHTML: 1 })").starts_with("TypeError"));
    CHECK(page->throws("trustedTypes.createPolicy('q', { createHTML: function () { throw new RangeError('no'); } }).createHTML('x')").starts_with("RangeError"));
    CHECK(page->throws("new TrustedHTML()").starts_with("TypeError"));
    CHECK(page->throws("TrustedTypePolicy.prototype.createHTML.call({}, 'x')").starts_with("TypeError"));
    CHECK(page->boolean(R"JS((function () {
        var d = trustedTypes.createPolicy('default', { createScript: function (s) { return s + ';'; } });
        if (trustedTypes.defaultPolicy !== d || String(d.createScript('a')) !== 'a;') return false;
        try { trustedTypes.createPolicy('default', {}); return false; } catch (e) { if (!(e instanceof TypeError)) return false; }
        trustedTypes.createPolicy('p', {}); // the same name twice is allowed without a directive
        return trustedTypes.emptyHTML instanceof TrustedHTML && String(trustedTypes.emptyHTML) === '' && trustedTypes.emptyHTML === trustedTypes.emptyHTML
            && trustedTypes.emptyScript instanceof TrustedScript && trustedTypes.isScript(trustedTypes.emptyScript);
    })())JS"));
    CHECK(page->boolean("trustedTypes.getAttributeType('script', 'src') === 'TrustedScriptURL' && trustedTypes.getAttributeType('SCRIPT', 'SRC') === 'TrustedScriptURL'"
                        " && trustedTypes.getAttributeType('iframe', 'srcdoc') === 'TrustedHTML' && trustedTypes.getAttributeType('div', 'onclick') === 'TrustedScript'"
                        " && trustedTypes.getAttributeType('object', 'data') === null && trustedTypes.getAttributeType('div', 'title') === null"
                        " && trustedTypes.getAttributeType('div', 'onfoo') === null"
                        " && trustedTypes.getAttributeType('script', 'href', 'http://www.w3.org/2000/svg') === 'TrustedScriptURL'"
                        " && trustedTypes.getAttributeType('script', 'src', 'http://www.w3.org/2000/svg') === null && trustedTypes.getAttributeType('a', 'href') === null"));
    // eval runs the code a TrustedScript carries, direct and indirect; any
    // other object still comes back as it is.
    CHECK(page->boolean(R"JS((function () {
        var p = trustedTypes.createPolicy('e', { createScript: function (s) { return s; } });
        var local = 40;
        var o = {};
        return eval(p.createScript('local + 2')) === 42 && (0, eval)(p.createScript('1 + 1')) === 2 && eval(o) === o && (0, eval)(o) === o
            && eval(p.createScript('typeof local')) === 'number' && (0, eval)(p.createScript('typeof local')) === 'undefined';
    })())JS"));
    CHECK(page->boolean("trustedTypes.getPropertyType('div', 'innerHTML') === 'TrustedHTML' && trustedTypes.getPropertyType('span', 'outerHTML') === 'TrustedHTML'"
                        " && trustedTypes.getPropertyType('script', 'text') === 'TrustedScript' && trustedTypes.getPropertyType('script', 'src') === 'TrustedScriptURL'"
                        " && trustedTypes.getPropertyType('iframe', 'srcdoc') === 'TrustedHTML' && trustedTypes.getPropertyType('div', 'textContent') === null"
                        " && trustedTypes.getPropertyType('x', 'innerHTML', 'http://www.w3.org/2000/svg') === 'TrustedHTML'"));
    CHECK_EQ(page->console, std::string(""));
}

// Members called on the wrong object (WebIDL's receiver check).
void test_interface_receivers()
{
    auto page = loaded("<!DOCTYPE html><body></body>");
    // A member on an interface's prototype answers for the interface's
    // objects alone (WebIDL §3.7.6, §3.7.7): not for a plain object, not for
    // the prototype itself, not for no object, not for another interface's.
    CHECK(page->boolean("Object.getOwnPropertyDescriptor(Navigator.prototype, 'userAgent').get.call(navigator) === navigator.userAgent"));
    CHECK(page->throws("Object.getOwnPropertyDescriptor(Navigator.prototype, 'userAgent').get.call({})") == "TypeError: Illegal invocation");
    CHECK(page->throws("Navigator.prototype.userAgent") == "TypeError: Illegal invocation");
    CHECK(page->throws("Object.getOwnPropertyDescriptor(Navigator.prototype, 'hardwareConcurrency').get.call(undefined)") == "TypeError: Illegal invocation");
    CHECK(page->throws("Object.getOwnPropertyDescriptor(History.prototype, 'length').get.call(navigator)") == "TypeError: Illegal invocation");
    CHECK(page->throws("Object.getOwnPropertyDescriptor(BarProp.prototype, 'visible').get.call({})") == "TypeError: Illegal invocation");
    CHECK(page->boolean("locationbar.visible === true && history.length >= 1 && document.createElement('video').audioTracks.length === 0"));
    // Setters too; and the receiver is judged before the arguments are counted.
    CHECK(page->throws("Object.getOwnPropertyDescriptor(History.prototype, 'scrollRestoration').set.call({}, 'auto')") == "TypeError: Illegal invocation");
    CHECK(page->throws("History.prototype.pushState.call({})") == "TypeError: Failed to execute 'pushState' on 'History': Illegal invocation");
    CHECK(page->throws("history.pushState()").starts_with("TypeError: Failed to execute 'pushState' on 'History': 2 arguments"));
    // A call with no receiver reaches the global object when it implements
    // the interface; the window's proxy stands for its window.
    CHECK(page->boolean("(function () { var add = EventTarget.prototype.addEventListener; var n = 0; add('x', function () { ++n; });"
                        " window.dispatchEvent(new Event('x')); window.addEventListener('y', function () { ++n; }); window.dispatchEvent(new Event('y')); return n === 2; })()"));
    CHECK(page->throws("EventTarget.prototype.addEventListener.call({}, 'x', function () {})") == "TypeError: Illegal invocation");
    // Another realm's copy of a member knows this realm's object by its
    // interface's name.
    CHECK(page->boolean("(function () { var f = document.createElement('iframe'); document.body.appendChild(f); var w = f.contentWindow;"
                        " var get = Object.getOwnPropertyDescriptor(w.Navigator.prototype, 'userAgent').get;"
                        " return get.call(navigator) === navigator.userAgent && get.call(w.navigator) === navigator.userAgent; })()"));
    // A member of Promise type rejects instead, for a wrong receiver and
    // for too few arguments alike; a lenient attribute answers undefined;
    // EventTarget's refusal is the short one; a value iterator's methods
    // are the Array prototype's.
    page->eval("var outcomes = [];"
               " Permissions.prototype.query.call({}, {}).catch(function (e) { outcomes.push('query ' + e.name + ': ' + e.message); });"
               " Permissions.prototype.query.call(navigator.permissions).catch(function (e) { outcomes.push('count ' + e.message); });"
               " Object.getOwnPropertyDescriptor(FontFaceSet.prototype, 'ready').get.call({}).catch(function (e) { outcomes.push('ready ' + e.message); });"
               " HTMLMediaElement.prototype.play.call({}).catch(function (e) { outcomes.push('play ' + e.name); });");
    for (int i = 0; i < 20 && page->realm->run_pending(); ++i) { }
    CHECK_EQ(page->string("outcomes.join('|')"),
        "query TypeError: Failed to execute 'query' on 'Permissions': Illegal invocation"
        "|count Failed to execute 'query' on 'Permissions': 1 argument required, but only 0 present."
        "|ready Failed to read the 'ready' property from 'FontFaceSet': Illegal invocation|play TypeError");
    CHECK(page->boolean("Object.getOwnPropertyDescriptor(HTMLElement.prototype, 'onmouseenter').get.call({}) === undefined"
                        " && Object.getOwnPropertyDescriptor(HTMLElement.prototype, 'onmouseenter').set.call({}, function () {}) === undefined"
                        " && Object.getOwnPropertyDescriptor(Document.prototype, 'onreadystatechange').get.call({}) === undefined"
                        " && document.body.onmouseenter === null"));
    CHECK(page->throws("Object.getOwnPropertyDescriptor(HTMLElement.prototype, 'onclick').get.call({})") == "TypeError: Illegal invocation");
    CHECK(page->throws("EventTarget.prototype.dispatchEvent.call({}, new Event('x'))") == "TypeError: Illegal invocation");
    CHECK(page->boolean("DOMTokenList.prototype.entries === Array.prototype.entries && DOMTokenList.prototype.forEach === Array.prototype.forEach"
                        " && DOMTokenList.prototype[Symbol.iterator] === Array.prototype.values"
                        " && (document.body.className = 'a b', Array.from(document.body.classList.keys()).join() === '0,1'"
                        " && Array.from(document.body.classList).join() === 'a,b' && Array.from(document.body.classList.entries()).join('|') === '0,a|1,b')"));
}

// The objects hanging off navigator that answer for themselves: each the
// standard's shape and the same object every read; the answers of an
// engine with no device, no permission granted and no system integration.
// Notifications (https://notifications.spec.whatwg.org/) with the permission
// denied: the interface is there, asking answers "denied" to the promise and
// to the old callback, and a notification made all the same hears `error`
// in a task and keeps what it was given.
void test_notifications_are_denied()
{
    auto page = loaded("<!DOCTYPE html><body></body>");
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    CHECK(page->boolean("typeof Notification === 'function' && Notification.length === 1 && Notification.prototype instanceof EventTarget"));
    CHECK_EQ(page->string("Notification.permission"), "denied");
    page->eval(R"JS(
        var out = [];
        Notification.requestPermission(function (answer) { out.push('callback ' + answer); })
            .then(function (answer) { out.push('promise ' + answer); });
        Notification.requestPermission(5).then(function () { out.push('resolved'); }, function (e) { out.push('refused ' + e.name); });
        navigator.permissions.query({ name: 'notifications' }).then(function (status) { out.push('query ' + status.state); });
        var n = new Notification('Hello', { body: 'there', tag: 't', dir: 'rtl', lang: 'en', icon: 'pic.png', data: { k: 1 }, silent: true, requireInteraction: 1 });
        n.onerror = function (e) { out.push('error ' + e.type + ' ' + e.isTrusted + ' ' + (e.target === n)); };
        n.addEventListener('show', function () { out.push('shown'); });
        out.push('made');
    )JS");
    pump();
    CHECK_EQ(page->string("out.slice().sort().join('|')"), "callback denied|error error true true|made|promise denied|query denied|refused TypeError");
    // Made before it was told: the error comes in a task.
    CHECK_EQ(page->string("out[0]"), "made");
    CHECK_EQ(page->string("[n.title, n.body, n.tag, n.dir, n.lang, n.icon, n.data.k, n.silent, n.requireInteraction].join('|')"),
        "Hello|there|t|rtl|en|https://example.test/dir/pic.png|1|true|true");
    CHECK_EQ(page->string("var plain = new Notification(7); [plain.title, plain.body, plain.dir, plain.icon, plain.data, plain.silent, plain.requireInteraction, plain.close()].join('|')"),
        "7||auto||||false|");
    CHECK_EQ(page->string("(function () { var seen = []; ['new Notification()', 'new Notification(\"a\", 5)', 'new Notification(\"a\", { dir: \"up\" })', 'Notification(\"a\")', 'Notification.prototype.title']"
                          ".forEach(function (code) { try { eval(code); seen.push('ok'); } catch (e) { seen.push(e.name); } }); return seen.join('|'); })()"),
        "TypeError|TypeError|TypeError|TypeError|TypeError");
    pump();
    CHECK(page->console.find("error:") == std::string::npos);
}

// Notifications with a host that shows them: the permission is the host's
// word, asking it goes to the host once and waits for the reader's answer,
// and a notification made with permission is the host's to show, with its
// events coming back by the name the host gave it.
void test_notifications_with_a_host()
{
    struct Host {
        std::string state = "default";
        bool acted = true;
        int asked = 0;
        std::vector<bindings::NotificationRequest> shown;
        std::vector<std::uint64_t> closed;
        std::uint64_t next = 40;
    } host;
    auto const page_with = [&host](std::string const& url) {
        bindings::HostHooks hooks;
        hooks.notification_permission = [&host] { return host.state; };
        hooks.ask_notification_permission = [&host] { ++host.asked; };
        hooks.user_activation = [&host] { return host.acted; };
        hooks.show_notification = [&host](bindings::NotificationRequest const& request) {
            host.shown.push_back(request);
            return ++host.next;
        };
        hooks.close_notification = [&host](std::uint64_t id) { host.closed.push_back(id); };
        auto page = std::make_unique<Page>("<!DOCTYPE html><body></body>", url, std::move(hooks));
        page->load();
        return page;
    };
    auto page = page_with("https://example.test/dir/page.html");
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    // Not asked yet.
    CHECK_EQ(page->string("Notification.permission"), "default");
    page->eval("var out = []; navigator.permissions.query({ name: 'notifications' }).then(function (status) { out.push('query ' + status.state); });");
    pump();
    CHECK_EQ(page->string("out.join('|')"), "query prompt");
    // Asked with no act of the reader's behind it: the reader is not
    // troubled, the answer is "default", and the console says why.
    host.acted = false;
    page->eval("out = []; Notification.requestPermission().then(function (answer) { out.push('unbidden ' + answer); });");
    pump();
    CHECK_EQ(host.asked, 0);
    CHECK_EQ(page->string("out.join('|')"), "unbidden default");
    CHECK(page->console.find("warn:Notification.requestPermission() was not asked of the reader") != std::string::npos);
    // Asked at a click: the host is asked once however many times the
    // page asks, and everyone waits for the answer.
    host.acted = true;
    page->eval("out = []; Notification.requestPermission(function (answer) { out.push('callback ' + answer); }).then(function (answer) { out.push('first ' + answer); });"
               " Notification.requestPermission().then(function (answer) { out.push('second ' + answer); });");
    pump();
    CHECK_EQ(host.asked, 1);
    CHECK_EQ(page->string("out.join('|')"), "");
    // A notification made while the question stands is not shown.
    page->eval("var early = new Notification('too soon'); early.onerror = function () { out.push('early error'); };");
    pump();
    CHECK_EQ(host.shown.size(), 0u);
    CHECK_EQ(page->string("out.join('|')"), "early error");
    // The reader allows it.
    host.state = "granted";
    page->realm->notification_permission_answered("granted");
    pump();
    CHECK_EQ(page->string("out.join('|')"), "early error|callback granted|first granted|second granted");
    CHECK_EQ(page->string("Notification.permission"), "granted");
    // An answer nobody is waiting for is nothing.
    page->realm->notification_permission_answered("denied");
    pump();
    CHECK_EQ(page->string("String(out.length)"), "4");
    // Known now: asking again answers at once and asks no one.
    page->eval("out = []; Notification.requestPermission().then(function (answer) { out.push('again ' + answer); });");
    pump();
    CHECK_EQ(host.asked, 1);
    CHECK_EQ(page->string("out.join('|')"), "again granted");

    // Shown by the host, with what the desktop is told of it.
    page->eval(R"JS(
        out = [];
        var n = new Notification('Hello', { body: 'there', tag: 'chat', silent: true, requireInteraction: true });
        ['show', 'click', 'close', 'error'].forEach(function (type) {
            n.addEventListener(type, function (e) { out.push(type + ' ' + e.isTrusted + ' ' + (e.target === n) + ' ' + e.cancelable); });
        });
    )JS");
    pump();
    CHECK_EQ(host.shown.size(), 1u);
    if (host.shown.size() == 1) {
        CHECK_EQ(host.shown[0].title, "Hello");
        CHECK_EQ(host.shown[0].body, "there");
        CHECK_EQ(host.shown[0].tag, "chat");
        CHECK(host.shown[0].silent);
        CHECK(host.shown[0].require_interaction);
    }
    CHECK_EQ(page->string("out.join('|')"), ""); // nothing until the host says
    page->realm->notification_event(41, "show");
    page->realm->notification_event(41, "click");
    page->realm->notification_event(99, "click"); // not one of this page's
    CHECK_EQ(page->string("out.join('|')"), "show true true false|click true true true");
    // Closed by the page: the host is told, and says when it is gone.
    page->eval("n.close();");
    CHECK(host.closed == (std::vector<std::uint64_t> { 41 }));
    page->realm->notification_event(41, "close");
    CHECK_EQ(page->string("out.slice(2).join('|')"), "close true true false");
    // Gone, it hears nothing more and closing it again tells no one.
    page->realm->notification_event(41, "click");
    page->eval("n.close();");
    CHECK_EQ(page->string("String(out.length)"), "3");
    CHECK_EQ(host.closed.size(), 1u);
    // One the page holds nowhere is kept while it shows, through a collection.
    page->eval("out = []; new Notification('kept').onclick = function (e) { out.push('kept ' + e.target.title); };");
    page->eval("(function () { var junk = []; for (var i = 0; i < 20000; ++i) junk.push({ i: i }); })()");
    page->realm->notification_event(42, "click");
    CHECK_EQ(page->string("out.join('|')"), "kept kept");
    // The desktop refused one: `error`, and it is no longer kept.
    page->eval("out = []; var refused = new Notification('no'); refused.onerror = function () { out.push('refused error'); }; refused.onclose = function () { out.push('refused close'); };");
    page->realm->notification_event(43, "error");
    page->realm->notification_event(43, "close");
    CHECK_EQ(page->string("out.join('|')"), "refused error");
    // A host that cannot show it (0): `error`, in a task.
    host.next = ~std::uint64_t { 0 }; // the next name wraps to 0
    page->eval("out = []; var unshown = new Notification('x'); unshown.onerror = function () { out.push('unshown error'); }; out.push('made');");
    pump();
    CHECK_EQ(page->string("out.join('|')"), "made|unshown error");
    CHECK(page->console.find("error:") == std::string::npos);

    // The reader said no: denied, nothing asked, nothing shown.
    host = Host {};
    host.state = "denied";
    page = page_with("https://example.test/");
    page->eval("var out = []; Notification.requestPermission().then(function (answer) { out.push('asked ' + answer); }); new Notification('x').onerror = function () { out.push('error'); };");
    pump();
    CHECK_EQ(page->string("Notification.permission + '|' + out.join('|')"), "denied|asked denied|error");
    CHECK_EQ(host.asked, 0);
    CHECK_EQ(host.shown.size(), 0u);
    // A page that is not a secure context is denied whatever the host says;
    // a frame's document of the page's origin speaks as the page does, one
    // of its own origin (sandboxed) is denied.
    host.state = "granted";
    page = page_with("http://example.test/");
    CHECK_EQ(page->string("Notification.permission"), "denied");
    page->eval("new Notification('x');");
    CHECK_EQ(host.shown.size(), 0u);
    page = page_with("http://localhost:8080/");
    CHECK_EQ(page->string("Notification.permission"), "granted");
    page = page_with("https://example.test/");
    CHECK_EQ(page->string("(function () { var f = document.createElement('iframe'); document.body.appendChild(f);"
                          " var g = document.createElement('iframe'); g.id = 'boxed'; g.setAttribute('sandbox', 'allow-scripts'); document.body.appendChild(g);"
                          " return Notification.permission + '|' + f.contentWindow.Notification.permission; })()"),
        "granted|granted");
    CHECK_EQ(string_in(frame_realm_of(*page, "boxed"), "Notification.permission"), "denied");
    // The same-origin frame's notification is the page's site's to show,
    // and its events reach the frame's object, not the page.
    host.shown.clear();
    page->eval("var f = document.querySelector('iframe').contentWindow; f.eval(\"var out = []; var n = new Notification('framed', { icon: 'pic.png' });"
               " n.onclick = function (e) { out.push('click ' + (e.target === n)); };\");");
    CHECK_EQ(host.shown.size(), 1u);
    if (host.shown.size() == 1) {
        CHECK_EQ(host.shown[0].title, "framed");
        CHECK_EQ(host.shown[0].icon, "https://example.test/pic.png"); // about:blank's base is the page's
    }
    page->realm->notification_event(host.next, "click");
    CHECK_EQ(page->string("f.eval('out.join(\"|\")')"), "click true");
    // A frame's ask goes through the page and the page's answer settles it.
    host = Host {};
    page = page_with("https://example.test/");
    page->eval("var f = document.createElement('iframe'); document.body.appendChild(f); var w = f.contentWindow;"
               " w.eval(\"var out = []; Notification.requestPermission().then(function (a) { out.push('framed ' + a); });\");");
    pump();
    CHECK_EQ(host.asked, 1);
    host.state = "granted";
    page->realm->notification_permission_answered("granted");
    pump();
    CHECK_EQ(page->string("w.eval('out.join(\"|\")')"), "framed granted");
    // A sandboxed frame is asked no one and told "denied".
    page->eval("var s = document.createElement('iframe'); s.id = 'boxed'; s.setAttribute('sandbox', 'allow-scripts'); document.body.appendChild(s);");
    bindings::Realm* const boxed = frame_realm_of(*page, "boxed");
    string_in(boxed, "var out = []; Notification.requestPermission().then(function (a) { out.push('boxed ' + a); }); ''");
    pump();
    for (int i = 0; boxed && i < 100 && boxed->run_pending(); ++i) { }
    CHECK_EQ(host.asked, 1);
    CHECK_EQ(string_in(boxed, "out.join('|')"), "boxed denied");
}

void test_navigator_objects()
{
    auto page = loaded("<!DOCTYPE html><body></body>");
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    CHECK(page->boolean("navigator.mediaCapabilities instanceof MediaCapabilities && navigator.mediaCapabilities === navigator.mediaCapabilities"
                        " && navigator.mediaSession instanceof MediaSession && navigator.mediaSession === navigator.mediaSession"
                        " && navigator.storage instanceof StorageManager && navigator.permissions instanceof Permissions && navigator.geolocation instanceof Geolocation"
                        " && navigator.mediaDevices instanceof MediaDevices && navigator.mediaDevices instanceof EventTarget && 'ondevicechange' in navigator.mediaDevices"
                        " && navigator.wakeLock instanceof WakeLock && navigator.credentials instanceof CredentialsContainer"));
    CHECK(page->boolean("GeolocationPositionError.PERMISSION_DENIED === 1 && GeolocationPositionError.prototype.TIMEOUT === 3 && typeof GeolocationPosition === 'function'"));
    CHECK(page->boolean("navigator.getGamepads().length === 0 && navigator.canShare({ url: 'https://a.test/' }) === false && navigator.canShare() === false"
                        " && typeof navigator.setAppBadge === 'function' && typeof navigator.requestMediaKeySystemAccess === 'function'"));
    // MediaMetadata and the session's state.
    CHECK(page->boolean("(function () { var m = new MediaMetadata({ title: 'T', artist: 'A', artwork: [{ src: 'art.png', sizes: '96x96' }] });"
                        " return m.title === 'T' && m.artist === 'A' && m.album === '' && m.artwork.length === 1 && m.artwork[0].src === 'https://example.test/dir/art.png'"
                        " && m.artwork[0].sizes === '96x96' && m.artwork[0].type === '' && Object.isFrozen(m.artwork) && Object.isFrozen(m.artwork[0])"
                        " && new MediaMetadata().artwork.length === 0 && (m.title = 'U', m.title === 'U') && (m.artwork = [], m.artwork.length === 0); })()"));
    CHECK(page->throws("new MediaMetadata({ artwork: [{}] })").starts_with("TypeError"));
    CHECK(page->throws("new MediaMetadata({ artwork: [{ src: 'http://[' }] })").starts_with("TypeError"));
    CHECK(page->throws("new MediaMetadata(5)").starts_with("TypeError"));
    CHECK(page->boolean("(function () { var s = navigator.mediaSession; var m = new MediaMetadata(); s.metadata = m; if (s.metadata !== m) return false; s.metadata = null;"
                        " if (s.metadata !== null) return false; s.playbackState = 'playing'; s.playbackState = 'bogus'; if (s.playbackState !== 'playing') return false;"
                        " s.setActionHandler('play', function () {}); s.setActionHandler('play', null); s.setPositionState({ duration: 10, position: 3, playbackRate: 1 });"
                        " s.setPositionState(); s.setPositionState({}); return true; })()"));
    CHECK(page->throws("navigator.mediaSession.metadata = {}").starts_with("TypeError"));
    CHECK(page->throws("navigator.mediaSession.setActionHandler('bogus', function () {})").starts_with("TypeError"));
    CHECK(page->throws("navigator.mediaSession.setActionHandler('pause', 1)").starts_with("TypeError"));
    CHECK(page->throws("navigator.mediaSession.setPositionState({ duration: -1 })").starts_with("TypeError"));
    CHECK(page->throws("navigator.mediaSession.setPositionState({ duration: 5, position: 6 })").starts_with("TypeError"));
    CHECK(page->throws("navigator.mediaSession.setPositionState({ duration: 5, playbackRate: 0 })").starts_with("TypeError"));
    CHECK(page->throws("navigator.mediaSession.setPositionState({ position: 1 })").starts_with("TypeError"));
    CHECK(page->throws("navigator.geolocation.getCurrentPosition()").starts_with("TypeError"));
    CHECK(page->throws("navigator.geolocation.getCurrentPosition(function () {}, 1)").starts_with("TypeError"));
    // The promises, in the order their reactions are queued; the position
    // refusals come through the error callbacks in tasks, last.
    page->eval(R"JS(
        var out = [];
        var caps = navigator.mediaCapabilities;
        caps.decodingInfo({ type: 'file', audio: { contentType: 'audio/wav' } }).then(function (i) { out.push('cap ' + i.supported + ' ' + i.smooth + ' ' + i.powerEfficient + ' ' + (i.configuration.type === 'file')); });
        caps.decodingInfo({ type: 'webrtc', audio: { contentType: 'audio/wav' } }).then(function (i) { out.push('rtc ' + i.supported); });
        caps.decodingInfo({ type: 'file', video: { contentType: 'video/webm' } }).catch(function (e) { out.push('novideo ' + e.name); });
        caps.decodingInfo({ type: 'file' }).catch(function (e) { out.push('neither ' + e.name); });
        caps.decodingInfo({ type: 'bogus', audio: { contentType: 'audio/wav' } }).catch(function (e) { out.push('type ' + e.name); });
        caps.decodingInfo({ type: 'file', audio: { contentType: 'audio/wav; foo=1' } }).catch(function (e) { out.push('param ' + e.name); });
        caps.decodingInfo().catch(function (e) { out.push('none ' + e.name); });
        caps.encodingInfo({ type: 'record', audio: { contentType: 'audio/wav' } }).then(function (i) { out.push('enc ' + i.supported); });
        navigator.storage.estimate().then(function (e) { out.push('est ' + (e.quota > 0) + ' ' + e.usage); });
        navigator.storage.persisted().then(function (v) { out.push('persisted ' + v); });
        navigator.storage.persist().then(function (v) { out.push('persist ' + v); });
        navigator.permissions.query({ name: 'geolocation' }).then(function (s) { out.push('perm ' + s.state + ' ' + s.name + ' ' + (s instanceof PermissionStatus) + ' ' + ('onchange' in s)); });
        navigator.permissions.query({ name: 'bogus' }).catch(function (e) { out.push('permbad ' + e.name); });
        navigator.permissions.query().catch(function (e) { out.push('permnone ' + e.name); });
        navigator.mediaDevices.enumerateDevices().then(function (d) { out.push('devices ' + d.length); });
        navigator.mediaDevices.getUserMedia({ audio: true }).catch(function (e) { out.push('gum ' + e.name); });
        navigator.mediaDevices.getUserMedia({}).catch(function (e) { out.push('gum0 ' + e.name); });
        navigator.mediaDevices.getDisplayMedia().catch(function (e) { out.push('gdm ' + e.name); });
        navigator.wakeLock.request('screen').catch(function (e) { out.push('wake ' + e.name); });
        navigator.wakeLock.request('bogus').catch(function (e) { out.push('wakebad ' + e.name); });
        navigator.credentials.get().catch(function (e) { out.push('cred ' + e.name); });
        navigator.credentials.store(1).catch(function (e) { out.push('store ' + e.name); });
        navigator.credentials.preventSilentAccess().then(function (v) { out.push('silent ' + v); });
        navigator.share({ title: 'x' }).catch(function (e) { out.push('share ' + e.name); });
        navigator.setAppBadge(3).then(function () { out.push('badge'); });
        navigator.requestMediaKeySystemAccess('com.widevine.alpha', [{}]).catch(function (e) { out.push('eme ' + e.name); });
        navigator.requestMediaKeySystemAccess('', [{}]).catch(function (e) { out.push('emeempty ' + e.name); });
        navigator.requestMediaKeySystemAccess('x', []).catch(function (e) { out.push('emenone ' + e.name); });
        navigator.geolocation.getCurrentPosition(function () { out.push('pos'); }, function (e) { out.push('geo ' + e.code + ' ' + (e.code === e.PERMISSION_DENIED) + ' ' + e.message); });
        var w = navigator.geolocation.watchPosition(function () { out.push('pos'); }, function (e) { out.push('watch ' + e.code); });
        out.push('watch id ' + (typeof w === 'number'));
        navigator.geolocation.clearWatch(w);
        navigator.geolocation.getCurrentPosition(function () { out.push('pos'); });
    )JS");
    pump();
    CHECK_EQ(page->string("out.join(' | ')"),
        "watch id true | cap true true true true | rtc false | novideo TypeError | neither TypeError | type TypeError | param TypeError | none TypeError"
        " | enc false | est true 0 | persisted false | persist false | perm denied geolocation true true | permbad TypeError | permnone TypeError"
        " | gum NotFoundError | gum0 TypeError | gdm NotAllowedError | wake NotAllowedError | wakebad TypeError | cred NotSupportedError"
        // (A key system not supported is refused after the configurations
        // are looked at in parallel, EME §3.1.1.1 step 6: after the
        // arguments refused at once.)
        " | store TypeError | silent undefined | share AbortError | badge | emeempty TypeError | emenone TypeError | devices 0 | eme NotSupportedError"
        " | geo 1 true User denied Geolocation | watch 1");
    CHECK_EQ(page->console, std::string(""));
}

} // namespace

// MutationObserver: what changed in a part of the tree, in one batch at the
// end of the turn. The component libraries the web is built with watch
// their own children with one, so an observer that takes registrations and
// says nothing leaves those components holding nothing.
void test_mutation_observer()
{
    auto page = loaded("<!DOCTYPE html><body><div id=box><span id=old>a</span></div><div id=other></div></body>");
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    page->eval(R"JS(
        var seen = [];
        var take = function () { var s = seen.join(' '); seen = []; return s; };
        var box = document.getElementById('box');
        var sameObserver = false;
        var mo = new MutationObserver(function (records, who) {
            sameObserver = who === mo;
            records.forEach(function (r) {
                seen.push(r.type + '|' + (r.attributeName || '-') + '|+' + r.addedNodes.length + '-' + r.removedNodes.length
                    + '|' + r.oldValue + '|' + (r.target === box ? 'box' : r.target.nodeName));
            });
        });
        mo.observe(box, { childList: true, attributes: true, characterData: true, subtree: true, characterDataOldValue: true });
        box.appendChild(document.createElement('b'));
        box.setAttribute('data-x', '1');
        document.getElementById('old').firstChild.data = 'z';
        // Nothing is delivered while the script that changed the tree is
        // still running: the batch comes at the checkpoint after it.
        var duringScript = seen.length;
    )JS");
    CHECK_EQ(page->string("duringScript + ''"), "0");
    pump();
    CHECK_EQ(page->string("take()"),
        "childList|-|+1-0|null|box attributes|data-x|+0-0|null|box characterData|-|+0-0|a|#text");
    CHECK(page->boolean("sameObserver"));

    // A record says where in the children the change was.
    page->eval("box.insertBefore(document.createElement('i'), box.firstChild);");
    pump();
    CHECK_EQ(page->string("take()"), "childList|-|+1-0|null|box");
    // Taking a node out of the tree is one record, and putting it in
    // another parent is two: it left one and joined the other.
    page->eval("var moved = box.firstChild; document.getElementById('other').appendChild(moved);");
    pump();
    CHECK_EQ(page->string("take()"), "childList|-|+0-1|null|box");

    // What it was not asked to watch, it does not report.
    page->eval(R"JS(
        var quiet = [];
        var narrow = new MutationObserver(function (r) { r.forEach(function (x) { quiet.push(x.type); }); });
        narrow.observe(box, { attributes: true, attributeFilter: ['data-y'] });
        box.setAttribute('data-x', '2');
        box.setAttribute('data-y', '3');
        box.appendChild(document.createElement('u'));
    )JS");
    pump();
    CHECK_EQ(page->string("quiet.join(',')"), "attributes");
    CHECK_EQ(page->string("take()"), "attributes|data-x|+0-0|null|box attributes|data-y|+0-0|null|box childList|-|+1-0|null|box");

    // Asked for, an attribute record carries the value before the change:
    // null for one just added, the old text for a change and for a removal.
    page->eval(R"JS(
        var olds = [];
        var withOld = new MutationObserver(function (r) { r.forEach(function (x) { olds.push(x.attributeName + '=' + x.oldValue); }); });
        withOld.observe(box, { attributes: true, attributeOldValue: true, attributeFilter: ['data-w'] });
        box.setAttribute('data-w', 'one');
        box.setAttribute('data-w', 'two');
        box.removeAttribute('data-w');
    )JS");
    pump();
    CHECK_EQ(page->string("olds.join(',')"), "data-w=null,data-w=one,data-w=two");
    page->eval("withOld.disconnect(); take();");

    // One that did not ask for the subtree hears only of its own node.
    page->eval(R"JS(
        var shallow = [];
        var near = new MutationObserver(function (r) { r.forEach(function (x) { shallow.push(x.type + ':' + x.target.nodeName); }); });
        near.observe(box, { childList: true });
        box.firstChild.appendChild(document.createElement('tt'));
        box.appendChild(document.createElement('kbd'));
    )JS");
    pump();
    CHECK_EQ(page->string("shallow.join(',')"), "childList:DIV");
    page->eval("near.disconnect(); take();");

    // Naming only a filter asks for attributes as well: the option counts
    // as spoken for, which is what keeps this from throwing.
    page->eval(R"JS(
        var filtered = [];
        var threw = '';
        var only = new MutationObserver(function (r) { r.forEach(function (x) { filtered.push(x.attributeName); }); });
        try { only.observe(box, { attributeFilter: ['data-z'] }); } catch (e) { threw = e.name; }
        box.setAttribute('data-q', '1');
        box.setAttribute('data-z', '2');
    )JS");
    pump();
    CHECK_EQ(page->string("threw + '/' + filtered.join(',')"), "/data-z");
    page->eval("only.disconnect(); take();");

    // takeRecords hands over what is waiting and leaves nothing behind;
    // disconnect ends it.
    page->eval("box.appendChild(document.createElement('em')); var taken = mo.takeRecords();");
    CHECK_EQ(page->string("taken.length + ' ' + taken[0].type + ' ' + mo.takeRecords().length"), "1 childList 0");
    pump();
    CHECK_EQ(page->string("take()"), "");
    page->eval("mo.disconnect(); box.appendChild(document.createElement('s'));");
    pump();
    CHECK_EQ(page->string("take()"), "");

    // The options must ask for something, and the target must be a node.
    CHECK_EQ(page->string("var r = ''; try { new MutationObserver(function () {}).observe(box, {}); } catch (e) { r = e.name; } r"), "TypeError");
    CHECK_EQ(page->string("var r = ''; try { new MutationObserver(function () {}).observe(7, { childList: true }); } catch (e) { r = e.name; } r"), "TypeError");
    CHECK_EQ(page->string("var r = ''; try { new MutationObserver(1); } catch (e) { r = e.name; } r"), "TypeError");
}

// IntersectionObserver with geometry the test decides: each element's box by
// its id, an 800 by 600 viewport, and a scroll position the test moves. The
// entries come only when a target crosses a threshold or goes in or out of
// view, and a page checking for the interface finds all of it.
void test_intersection_observer()
{
    std::map<std::string, bindings::LayoutBox> boxes;
    boxes["top"] = { 0, 100, 200, 100 }; // wholly in view
    boxes["half"] = { 0, 550, 200, 100 }; // half in view: 550 to 650 against 0 to 600
    boxes["below"] = { 0, 2000, 200, 100 }; // out of view until the page scrolls
    std::pair<int, int> scroll { 0, 0 };
    bindings::HostHooks hooks;
    hooks.layout_box = [&boxes](dom::Element const& element) -> std::optional<bindings::LayoutBox> {
        dom::Attr const* const id = element.find_attribute("id");
        if (id == nullptr)
            return std::nullopt;
        auto const it = boxes.find(id->value);
        if (it == boxes.end())
            return std::nullopt;
        return it->second;
    };
    hooks.scroll_position = [&scroll](dom::Document const&) { return scroll; };
    hooks.viewport_width = 800;
    hooks.viewport_height = 600;
    auto page = std::make_unique<Page>(
        "<!DOCTYPE html><body><div id=top></div><div id=half></div><div id=below></div><div id=none></div></body>",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    auto const pump = [&page] {
        for (int i = 0; i < 10 && page->realm->run_pending(); ++i) { }
    };
    page->eval(R"JS(
        var log = [];
        var take = function () { var s = log.join(' '); log = []; return s; };
        var io = new IntersectionObserver(function (entries, observer) {
            entries.forEach(function (e) { log.push(e.target.id + ':' + e.isIntersecting + ':' + e.intersectionRatio); });
        }, { threshold: [0, 0.5, 1] });
        ['top', 'half', 'below', 'none'].forEach(function (id) { io.observe(document.getElementById(id)); });
    )JS");
    pump();
    CHECK_EQ(page->string("take()"), "top:true:1 half:true:0.5 below:false:0 none:false:0");
    // Nothing has moved, so there is nothing more to say.
    page->clock += 1000;
    pump();
    CHECK_EQ(page->string("take()"), "");
    // Scrolling takes two out of view and brings the third in.
    scroll = { 0, 1500 };
    page->clock += 50;
    pump();
    CHECK_EQ(page->string("take()"), "top:false:0 half:false:0 below:true:1");
    // The entry's rectangles are in the viewport's coordinates.
    page->eval(R"JS(
        var rects = '';
        var measuring = new IntersectionObserver(function (entries) {
            var e = entries[0];
            rects = [e.boundingClientRect.y, e.intersectionRect.height, e.rootBounds.height, typeof e.time].join(',');
        });
        measuring.observe(document.getElementById('below'));
    )JS");
    pump();
    CHECK_EQ(page->string("rects"), "500,100,600,number");
    // rootMargin grows the root: a margin of 1500px at the bottom brings the
    // first one back into what the second observer calls view.
    page->eval(R"JS(
        var near = '';
        var ahead = new IntersectionObserver(function (entries) { near = entries.map(function (e) { return e.target.id + ':' + e.isIntersecting; }).join(' '); },
            { rootMargin: '1500px 0px 0px 0px' });
        ahead.observe(document.getElementById('top'));
    )JS");
    pump();
    CHECK_EQ(page->string("near"), "top:true");
    // takeRecords hands over what is waiting; unobserve and disconnect end it.
    page->eval("io.unobserve(document.getElementById('below')); ahead.disconnect(); measuring.disconnect();");
    scroll = { 0, 0 };
    page->clock += 50;
    pump();
    CHECK_EQ(page->string("take()"), "top:true:1 half:true:0.5");
    // Crossing a threshold while staying in view is news too; and a box that
    // moves with no change to the tree (a picture arriving above it) is seen
    // on the quarter-second refresh.
    boxes["half"] = { 0, 575, 200, 100 };
    page->clock += 300;
    pump();
    CHECK_EQ(page->string("take()"), "half:true:0.25");

    // The interface as a page checks for it before deciding to bring its own.
    CHECK(page->boolean("'intersectionRatio' in IntersectionObserverEntry.prototype && 'isIntersecting' in IntersectionObserverEntry.prototype"));
    CHECK_EQ(page->string("new IntersectionObserver(function () {}, { rootMargin: '10px 5%' }).rootMargin"), "10px 5% 10px 5%");
    CHECK_EQ(page->string("new IntersectionObserver(function () {}).rootMargin"), "0px 0px 0px 0px");
    CHECK_EQ(page->string("new IntersectionObserver(function () {}, { threshold: [1, 0, 0.5] }).thresholds.join()"), "0,0.5,1");
    CHECK(page->boolean("new IntersectionObserver(function () {}).root === null"));
    CHECK(page->throws("new IntersectionObserver(function () {}, { threshold: 2 })").starts_with("RangeError"));
    CHECK(page->throws("new IntersectionObserver(function () {}, { rootMargin: '10' })").starts_with("SyntaxError"));
    CHECK(page->throws("new IntersectionObserver(function () {}, { root: {} })").starts_with("TypeError"));
    CHECK(page->throws("new IntersectionObserver(function () {}).observe({})").starts_with("TypeError"));
    CHECK_EQ(page->realm->stats().uncaught_errors, 0);
}

// Custom elements: a page names a class of its own and the tree becomes it.
// Almost every page built out of components rests on this, so what is
// checked here is the whole of what one needs — the element already in the
// markup becoming an instance, the callbacks as it arrives, changes and
// leaves, and the ways a page can get it wrong.
// The event interfaces declared by their members, Touch and DataTransfer:
// each constructs from its dictionary, and the ones the engine fires carry
// their members.
void test_event_interfaces()
{
    auto page = loaded("<!DOCTYPE html><body><script>var shown = ''; addEventListener('pageshow', function (e) {"
                       " shown = (e instanceof PageTransitionEvent) + ' ' + e.persisted; });</script>"
                       "<form id=f><input name=a value=1></form><input id=file type=file></body>");
    CHECK_EQ(page->string("shown"), "true false");
    CHECK_EQ(page->string("var s = new StorageEvent('storage', { key: 'k', newValue: 'v' }); [s.key, s.oldValue, s.newValue, s.url, s.storageArea].join('|')"),
        "k||v||");
    CHECK(page->boolean("new StorageEvent('storage').key === null && new PageTransitionEvent('pageshow', { persisted: true }).persisted"));
    page->eval(R"JS(
        var dt = new DataTransfer();
        dt.setData('text', 'hello');
        dt.items.add('<b>x</b>', 'text/html');
        var drag = new DragEvent('drop', { dataTransfer: dt, clientX: 5, bubbles: true });
    )JS");
    CHECK_EQ(page->string("[dt.getData('text/plain'), dt.types.join(','), dt.items.length, dt.files.length, dt.files instanceof FileList].join('|')"),
        "hello|text/plain,text/html|2|0|true");
    CHECK(page->boolean("drag instanceof MouseEvent && drag.dataTransfer === dt && drag.clientX === 5 && drag.bubbles"));
    CHECK(page->boolean("new ClipboardEvent('paste', { clipboardData: dt }).clipboardData === dt && new ClipboardEvent('copy').clipboardData === null"));
    CHECK(page->boolean("var m = new MediaQueryListEvent('change', { matches: true, media: '(x)' }); m.matches && m.media === '(x)'"));
    CHECK(page->boolean("new CompositionEvent('compositionend', { data: 'ü' }).data === 'ü' && new CompositionEvent('x') instanceof UIEvent"));
    CHECK(page->boolean("var t = new Touch({ identifier: 1, target: document.body, clientX: 3 }); var te = new TouchEvent('touchstart', { touches: [t], ctrlKey: true });"
                        " te.touches.length === 1 && te.touches[0].clientX === 3 && te.touches.item(0) === t && te.changedTouches.length === 0 && te.ctrlKey"));
    CHECK_EQ(page->string("var r = ''; try { new FormDataEvent('formdata'); } catch (e) { r = e.name; } r"), "TypeError");
    CHECK_EQ(page->string("var r = ''; try { new BeforeUnloadEvent('beforeunload'); } catch (e) { r = e.name; } r"), "TypeError");
    page->eval("f.addEventListener('formdata', function (e) { e.formData.append('added', String(e instanceof FormDataEvent)); });");
    CHECK_EQ(page->string("var d = new FormData(f); d.get('a') + ' ' + d.get('added')"), "1 true");
    CHECK(page->boolean("file.files instanceof FileList && file.files.length === 0 && file.files === file.files && f.a.files === null"));
    CHECK(page->boolean("file.files = dt.files; file.files === dt.files"));
}

// DataTransfer's items (HTML §6.11.3.2–3): a live list indexed as an array,
// the same item for the same entry, an item taken away disabled; strings
// handed to a callback in a task, files as Files and as entries; and a
// store that is read-only (a paste's, a drop's) changed by nothing.
void test_data_transfer_items()
{
    auto page = loaded("<!DOCTYPE html><body></body>");
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    page->eval(R"JS(
        var dt = new DataTransfer();
        var list = dt.items;
        var first = list.add('hello', 'text/plain');
        var file = new File(['abc'], 'a.txt', { type: 'text/plain' });
        var second = list.add(file);
        dt.setData('text/html', '<b>x</b>');
    )JS");
    CHECK(page->boolean("dt.items === list && list instanceof DataTransferItemList && first instanceof DataTransferItem"));
    // Strings first, then files; the list follows setData as it happens.
    CHECK_EQ(page->string("[list.length, list[0].kind, list[0].type, list[1].kind, list[1].type, list[2].kind, list[2].type].join('|')"),
        "3|string|text/plain|string|text/html|file|text/plain");
    CHECK(page->boolean("list[0] === first && list[2] === second && second.getAsFile() === file && dt.files[0] === file && dt.files.length === 1"));
    CHECK_EQ(page->string("dt.types.join(',')"), "text/plain,text/html,Files");
    CHECK_EQ(page->string("var e = first.getAsFile(); String(e) + ' ' + second.getAsFile().name"), "null a.txt");
    // A file's entry: its name, its place, and the File in a task.
    page->eval("var out = []; var entry = second.webkitGetAsEntry(); entry.file(function (f) { out.push('file ' + (f === file)); });"
               " first.getAsString(function (s) { out.push('string ' + s); }); out.push('asked');");
    CHECK_EQ(page->string("[entry instanceof FileSystemFileEntry, entry instanceof FileSystemEntry, entry.isFile, entry.isDirectory, entry.name, entry.fullPath, String(first.webkitGetAsEntry())].join('|')"),
        "true|true|true|false|a.txt|/a.txt|null");
    pump();
    CHECK_EQ(page->string("out.join('|')"), "asked|file true|string hello");
    // Taken away: the item is disabled, and stays so.
    page->eval("list.remove(0);");
    CHECK_EQ(page->string("[list.length, first.kind, first.type, list[0].type, list[1] === second].join('|')"), "2||" "|text/html|true");
    page->eval("dt.setData('text/plain', 'again');");
    CHECK(page->boolean("list.length === 3 && list[1] !== first && first.kind === ''"));
    // clearData leaves the files; clear() takes everything.
    page->eval("dt.clearData();");
    CHECK(page->boolean("list.length === 1 && list[0] === second && dt.files.length === 1"));
    CHECK_EQ(page->string("var r = ''; try { list.add('x', 'text/plain'); list.add('y', 'TEXT/PLAIN'); } catch (e) { r = e.name; } r"), "NotSupportedError");
    page->eval("list.clear();");
    CHECK(page->boolean("list.length === 0 && dt.files.length === 0 && second.kind === '' && second.getAsFile() === null"));
    CHECK(page->boolean("Array.prototype.indexOf.call(list, second) === -1"));

    // A paste's store: read, never changed — and an item's string still read.
    page->eval(R"JS(
        var pasted = null;
        document.addEventListener('paste', function (e) {
            pasted = e.clipboardData;
            var r = pasted.items.add('nope', 'text/x-other');
            pasted.items.clear();
            window.addResult = String(r);
        });
    )JS");
    bindings::Realm::ClipboardItems items;
    items.text = "pasted words";
    page->realm->clipboard_event("paste", &items);
    CHECK_EQ(page->string("[addResult, pasted.items.length, pasted.items[0].kind, pasted.items[0].type].join('|')"), "null|1|string|text/plain");
    page->eval("out = []; pasted.items[0].getAsString(function (s) { out.push(s); });");
    pump();
    CHECK_EQ(page->string("out.join('|')"), "pasted words");
}

// Live collections: what a script keeps of the tree follows it — the
// scripts the parser has added since, a class changed, a child removed —
// and a form answers for its controls by name.
void test_live_collections()
{
    auto page = loaded("<!DOCTYPE html><body><script>var scripts = document.getElementsByTagName('script'); var first = scripts.length;</script>"
                       "<script>var second = scripts.length;</script>"
                       "<div id=box><p class=a>1</p><p class=b>2</p></div>"
                       "<form id=f><input name=q value=typed><input type=radio name=r value=x><input type=radio name=r value=y checked>"
                       "<label>Q <input id=inner></label></form></body>");
    CHECK_EQ(page->string("first + ' ' + second + ' ' + scripts.length"), "1 2 2");
    CHECK(page->boolean("box.childNodes === box.childNodes && box.children === box.children && document.forms === document.forms"));
    page->eval(R"JS(
        var kids = box.childNodes, items = box.getElementsByClassName('a'), forms = document.forms;
        var before = kids.length + ' ' + items.length + ' ' + forms.length;
        box.lastChild.className = 'a';
        box.appendChild(document.createElement('p'));
        document.body.appendChild(document.createElement('form'));
    )JS");
    CHECK_EQ(page->string("before + ' / ' + kids.length + ' ' + items.length + ' ' + forms.length"), "2 1 1 / 3 2 2");
    page->eval("while (box.firstChild) box.removeChild(box.firstChild);");
    CHECK_EQ(page->string("kids.length + ' ' + items.length + ' ' + box.children.length + ' ' + kids.item(0)"), "0 0 0 null");
    CHECK(page->boolean("f.q === f.elements.q && f.q.value === 'typed' && f.elements.namedItem('q') === f.q"));
    CHECK(page->boolean("f.r instanceof RadioNodeList && f.r.length === 2 && f.r.value === 'y'"));
    CHECK(page->boolean("typeof f.submit === 'function' && f.elements.length === 4 && f.length === 4"));
    page->eval("var named = document.createElement('input'); named.name = 'submit'; f.appendChild(named);");
    CHECK(page->boolean("f.submit === named && f.elements.length === 5"));
    CHECK(page->boolean("inner.labels.length === 1 && inner.labels === inner.labels"));
    page->eval("var labels = inner.labels; inner.parentNode.insertBefore(document.createElement('input'), inner);");
    CHECK_EQ(page->number("labels.length"), 0);
    CHECK(page->boolean("Array.prototype.map.call(document.getElementsByTagName('input'), function (e) { return e.name; }).length === 6"));
}

void test_custom_elements()
{
    auto page = loaded(R"HTML(<!DOCTYPE html><body><my-card title=first>light</my-card><div id=host></div></body>)HTML");
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    page->eval(R"JS(
        var log = [];
        var take = function () { var s = log.join(' '); log = []; return s; };
        var host = document.getElementById('host');
        class MyCard extends HTMLElement {
            static get observedAttributes() { return ['title']; }
            constructor() { super(); this.built = true; log.push('made'); }
            connectedCallback() { log.push('in:' + this.getAttribute('title')); this.textContent = 'CARD'; }
            disconnectedCallback() { log.push('out'); }
            attributeChangedCallback(name, was, now) { log.push('attr:' + name + ':' + was + ':' + now); }
        }
    )JS");
    // Nothing happens to it until the name is defined.
    CHECK_EQ(page->string("document.querySelector('my-card').textContent + ' ' + take()"), "light ");
    CHECK(page->boolean("document.querySelector('my-card').built === undefined"));

    // Defining it upgrades what is already there: the constructor, then the
    // attributes it watches, then the document it is already in.
    page->eval("customElements.define('my-card', MyCard);");
    CHECK_EQ(page->string("take()"), "made attr:title:null:first in:first");
    CHECK(page->boolean("document.querySelector('my-card') instanceof MyCard"));
    CHECK(page->boolean("document.querySelector('my-card').built === true"));
    CHECK_EQ(page->string("document.querySelector('my-card').textContent"), "CARD");
    CHECK_EQ(page->string("document.querySelector('my-card').constructor.name"), "MyCard");

    // An element the document makes is already one of them, and is in no
    // tree until something puts it in one.
    page->eval("var made = document.createElement('my-card');");
    CHECK_EQ(page->string("(made instanceof MyCard) + ' ' + made.localName + ' ' + made.isConnected + ' ' + take()"), "true my-card false made");
    page->eval("made.setAttribute('title', 'second'); host.appendChild(made);");
    CHECK_EQ(page->string("take()"), "attr:title:null:second in:second");
    CHECK_EQ(page->string("made.textContent"), "CARD");
    // A change says what the value was, and so does a removal: a component
    // that compares the two ignores a change that reports none, which is how
    // Polymer's disable-upgrade kept a whole application asleep.
    page->eval("made.setAttribute('title', 'third'); made.removeAttribute('title');");
    CHECK_EQ(page->string("take()"), "attr:title:second:third attr:title:third:null");
    // An attribute it does not watch says nothing; leaving the tree does.
    page->eval("made.setAttribute('hidden', ''); made.remove();");
    CHECK_EQ(page->string("take() + ' ' + made.isConnected"), "out false");
    // Made by the class itself, it is an element like any other.
    page->eval("var byHand = new MyCard(); host.appendChild(byHand);");
    CHECK_EQ(page->string("byHand.localName + ' ' + (byHand.parentNode === host) + ' ' + take()"), "my-card true made in:null");

    // A definition that arrives after the element does upgrades it where it
    // stands, callbacks and all.
    page->eval(R"JS(
        host.appendChild(document.createElement('my-late'));
        class Late extends HTMLElement { connectedCallback() { log.push('late in'); } }
        customElements.define('my-late', Late);
    )JS");
    CHECK_EQ(page->string("take()"), "late in");
    CHECK(page->boolean("host.querySelector('my-late') instanceof Late"));

    // A template's contents cloned into the document are upgraded as the
    // clone is made, before anything inserts them: a framework stamps a
    // template and sets data on what it stamped, and must be setting it on
    // the class. The template's own contents, in a document with no
    // registry, stay as they are.
    page->eval(R"JS(
        var template = document.createElement('template');
        template.innerHTML = '<div><my-card title=stamped></my-card></div>';
        var stamped = document.importNode(template.content, true);
        var inStamp = stamped.firstChild.firstChild;
    )JS");
    CHECK_EQ(page->string("(inStamp instanceof MyCard) + ' ' + inStamp.built + ' ' + inStamp.isConnected + ' ' + take()"),
        "true true false made attr:title:null:stamped");
    CHECK(page->boolean("!(template.content.firstChild.firstChild instanceof MyCard)"));
    page->eval("host.appendChild(stamped);");
    CHECK_EQ(page->string("take()"), "in:stamped");
    // cloneNode makes an upgraded copy too, connected or not.
    page->eval("var copy = inStamp.cloneNode(false);");
    CHECK_EQ(page->string("(copy instanceof MyCard) + ' ' + copy.isConnected + ' ' + take()"), "true false made attr:title:null:stamped");

    // The registry answers for what it holds.
    CHECK(page->boolean("customElements.get('my-card') === MyCard"));
    CHECK(page->boolean("customElements.get('my-nothing') === undefined"));
    CHECK_EQ(page->string("customElements.getName(MyCard)"), "my-card");
    page->eval("customElements.whenDefined('my-card').then(function (c) { log.push('when:' + (c === MyCard)); });");
    pump();
    CHECK_EQ(page->string("take()"), "when:true");
    // Asked before the name is defined, the promise waits for the
    // definition and is settled with its constructor: after the elements
    // of that name were upgraded, and once the defining script has
    // returned — so what the script does right after define() is done by
    // then. Every ask for one name is answered with the same promise.
    page->eval("var early = customElements.whenDefined('my-later');"
               "early.then(function (c) { log.push('later:' + (c === MyLater) + ':' + registered); });"
               "(async function () { await customElements.whenDefined('my-later'); log.push('awaited'); })();"
               "var registered = false; var same = early === customElements.whenDefined('my-later');"
               "document.body.appendChild(document.createElement('my-later'));");
    pump();
    CHECK_EQ(page->string("same + ' ' + take()"), "true ");
    page->eval("class MyLater extends HTMLElement { constructor() { super(); log.push('made'); } }"
               "customElements.define('my-later', MyLater); log.push('defined'); registered = true;");
    pump();
    CHECK_EQ(page->string("take()"), "made defined later:true:true awaited");
    CHECK(page->boolean("early !== customElements.whenDefined('my-later')"));

    // The ways a page can get it wrong.
    CHECK_EQ(page->string("var r = ''; try { customElements.define('nodash', MyCard); } catch (e) { r = e.name; } r"), "SyntaxError");
    CHECK_EQ(page->string("var r = ''; try { customElements.define('my-card', class extends HTMLElement {}); } catch (e) { r = e.name; } r"), "NotSupportedError");
    CHECK_EQ(page->string("var r = ''; try { customElements.define('my-again', MyCard); } catch (e) { r = e.name; } r"), "NotSupportedError");
    CHECK_EQ(page->string("var r = ''; try { customElements.define('my-thing', {}); } catch (e) { r = e.name; } r"), "TypeError");
    CHECK_EQ(page->string("var r = ''; try { new HTMLElement(); } catch (e) { r = e.name; } r"), "TypeError");

    // A constructor that throws leaves the element as it was and the page
    // carries on: it is reported, not fatal, and never tried again.
    page->eval(R"JS(
        host.appendChild(document.createElement('my-bad'));
        class Bad extends HTMLElement { constructor() { super(); throw new Error('no'); } }
        customElements.define('my-bad', Bad);
    )JS");
    CHECK(page->console.find("no") != std::string::npos);
    // Its super() had already run, so it wears the class's prototype, as it
    // does in a browser; what it never gets is the callbacks, nor a second
    // attempt at its constructor.
    CHECK(page->boolean("host.querySelector('my-bad') instanceof Bad"));
    CHECK_EQ(page->string("host.querySelector('my-bad').localName + ' ' + take()"), "my-bad ");
    page->eval("host.querySelector('my-bad').remove();");
    CHECK_EQ(page->string("take()"), "");

    // An upgrade reports every attribute the element had, even when the
    // first callback sets more of them: the element's attribute list grows
    // under the upgrade, and a loop still holding the old list would read
    // what it left behind — moved-from names, which are watched by nobody
    // (GitHub's elements set attributes from attributeChangedCallback).
    page->eval(R"JS(
        host.innerHTML = '<my-grow data-first-long-name="first value that is long"'
            + ' data-second-long-name="second value that is long" data-third-long-name="third value that is long"></my-grow>';
        take(); // the cards that were in the host left it
        class Grow extends HTMLElement {
            static get observedAttributes() { return ['data-first-long-name', 'data-second-long-name', 'data-third-long-name']; }
            attributeChangedCallback(name, was, now) {
                log.push('attr:' + name + ':' + now);
                if (name === 'data-first-long-name') {
                    for (var i = 0; i < 8; i++) this.setAttribute('data-added-long-name-' + i, 'added value ' + i);
                }
            }
        }
        customElements.define('my-grow', Grow);
    )JS");
    CHECK_EQ(page->string("take()"), "attr:data-first-long-name:first value that is long"
        " attr:data-second-long-name:second value that is long attr:data-third-long-name:third value that is long");
    CHECK_EQ(page->string("'' + host.querySelector('my-grow').attributes.length"), "11");

    // ElementInternals: a form-associated class takes its internals in its
    // constructor — a parsed element's too, as it is upgraded — gives its
    // form a value, says it is invalid, keeps custom states :state() sees,
    // and is told its form and its disabled state as they change.
    page->eval(R"JS(
        class MyField extends HTMLElement {
            static formAssociated = true;
            constructor() { super(); this.i = this.attachInternals(); this.i.setFormValue('typed'); }
            formAssociatedCallback(form) { log.push('form:' + (form ? form.id : null)); }
            formDisabledCallback(disabled) { log.push('disabled:' + disabled); }
            formResetCallback() { log.push('reset'); }
        }
        host.innerHTML = '<form id=f><fieldset><my-field name=q></my-field></fieldset></form>';
        customElements.define('my-field', MyField);
        var field = host.querySelector('my-field');
    )JS");
    CHECK_EQ(page->string("take()"), "form:f");
    CHECK(page->boolean("field.i instanceof ElementInternals && field.i.form === host.firstChild"));
    CHECK_EQ(page->string("var r = ''; try { field.attachInternals(); } catch (e) { r = e.name; } r"), "NotSupportedError");
    CHECK_EQ(page->string("new FormData(host.firstChild).get('q')"), "typed");
    CHECK(page->boolean("host.firstChild.elements[0] === host.querySelector('fieldset') && host.firstChild.elements[1] === field"));
    CHECK(page->boolean("field.i.willValidate && field.i.checkValidity() && field.matches(':valid')"));
    page->eval("field.i.setValidity({ valueMissing: true }, 'Fill it in');");
    CHECK(page->boolean("!field.i.validity.valid && field.i.validity.valueMissing && field.matches(':invalid') && !host.firstChild.checkValidity()"));
    CHECK_EQ(page->string("field.i.validationMessage"), "Fill it in");
    CHECK_EQ(page->string("var r = ''; try { field.i.setValidity({ customError: true }); } catch (e) { r = e.name; } r"), "TypeError");
    page->eval("field.i.states.add('open');");
    CHECK(page->boolean("field.matches(':state(open)') && !field.matches(':state(Open)') && field.i.states.has('open') && field.i.states.size === 1"));
    page->eval("host.querySelector('fieldset').disabled = true;");
    CHECK(page->boolean("field.matches(':disabled') && !field.i.willValidate && new FormData(host.firstChild).get('q') === null"));
    page->eval("host.querySelector('fieldset').disabled = false; host.firstChild.reset(); document.body.appendChild(field);");
    CHECK_EQ(page->string("take()"), "disabled:true disabled:false reset form:null");
    // An element that is not form-associated has internals, but no form.
    CHECK_EQ(page->string("var r = ''; try { new Grow().attachInternals().form; } catch (e) { r = e.name; } r"), "NotSupportedError");
}

// What a player reads and sets on the element beside playback: a
// DOMException it constructs is no exception raised, the muted attribute
// mutes at creation and defaultMuted reflects it, currentSrc is empty until
// the resource selection ran, the track lists exist and are empty, the
// playback quality and the webkit counters read, the pitch switch is kept,
// and a frame callback can be asked for and taken back.
void test_media_element_extras()
{
    auto page = loaded("<!DOCTYPE html><body><video id=v muted></video><video id=w></video><audio id=a></audio></body>");
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    std::uint64_t const throws_before = page->realm->interpreter().throws();
    CHECK_EQ(page->string("(function () { var e = new DOMException('m', 'AbortError'); return e.name + ' ' + e.message + ' ' + e.code + ' ' + (e instanceof Error); })()"),
        "AbortError m 20 true");
    CHECK_EQ(page->realm->interpreter().throws(), throws_before);
    CHECK_EQ(page->string("[v.muted, v.defaultMuted, w.muted, w.defaultMuted].join()"), "true,true,false,false");
    CHECK_EQ(page->string("v.muted = false; v.defaultMuted = false; w.defaultMuted = true; [v.muted, v.hasAttribute('muted'), w.muted, w.hasAttribute('muted')].join()"),
        "false,false,false,true");
    CHECK_EQ(page->string("w.src = 'clip.webm'; w.currentSrc + ' ' + w.networkState"), " 3");
    pump();
    CHECK_EQ(page->string("w.currentSrc"), "https://example.test/dir/clip.webm");
    CHECK_EQ(page->string("[v.textTracks.length, v.audioTracks.length, v.videoTracks.length, v.textTracks instanceof TextTrackList, v.audioTracks instanceof EventTarget,"
                          " v.videoTracks.getTrackById('x'), v.textTracks === v.textTracks, a.audioTracks instanceof AudioTrackList].join()"),
        "0,0,0,true,true,,true,true");
    CHECK_EQ(page->string("var q = v.getVideoPlaybackQuality(); [q instanceof VideoPlaybackQuality, typeof q.creationTime, q.totalVideoFrames, q.droppedVideoFrames,"
                          " q.corruptedVideoFrames, v.webkitDecodedFrameCount, v.webkitDroppedFrameCount].join()"),
        "true,number,0,0,0,0,0");
    CHECK_EQ(page->string("v.preservesPitch + ' ' + (v.preservesPitch = false, v.preservesPitch) + ' ' + a.preservesPitch"), "true false true");
    CHECK_EQ(page->string("var id = v.requestVideoFrameCallback(function () {}); [typeof id, id > 0, v.cancelVideoFrameCallback(id), typeof a.requestVideoFrameCallback].join()"),
        "number,true,,undefined");
    CHECK(page->throws("v.requestVideoFrameCallback(1)").starts_with("TypeError"));
}

// The rules a MediaSource player leans on: updatestart is owed from the
// call even when abort() comes first, media arriving is progress on the
// element, a duration inside the last frame is rounded up to its end and
// one before the latest frame refused, a seek into nothing buffered says
// waiting, and a clock held at the buffered end repeats no timeupdate.
// Objects whose elements the bindings answer by index — a MediaSource's
// sourceBuffers, a window's frames — read through one computed key again
// and again: each read is the object's answer at that moment, never an
// answer an earlier read left behind. The collector is off here, so that
// nothing empties the engine's caches between two reads.
void test_indexed_host_objects_by_computed_key()
{
    auto page = loaded("<!DOCTYPE html><body><video id=v></video></body>");
    page->realm->interpreter().heap().set_stress(false);
    page->eval(R"JS(
        var ms = new MediaSource(), sb = null;
        ms.addEventListener('sourceopen', function () { sb = ms.addSourceBuffer('video/webm; codecs="vp9"'); }, { once: true });
        document.getElementById('v').src = URL.createObjectURL(ms);
        function at(list, k) { return list[k]; }
        function reads(list, k, expected) { var got = []; for (var r = 0; r < 4; r++) got.push(at(list, k) === expected); return got.join(); }
    )JS");
    for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    CHECK(page->boolean("sb !== null && ms.sourceBuffers.length === 1"));
    CHECK_EQ(page->string("reads(ms.sourceBuffers, 0, sb) + ' ' + reads(ms.sourceBuffers, 1, undefined)"), "true,true,true,true true,true,true,true");
    page->eval("var second = ms.addSourceBuffer('audio/webm; codecs=\"opus\"');");
    CHECK_EQ(page->string("reads(ms.sourceBuffers, 1, second) + ' ' + reads(ms.sourceBuffers, 0, sb)"), "true,true,true,true true,true,true,true");
    CHECK_EQ(page->string("reads(window, 0, undefined)"), "true,true,true,true");
    page->eval("var f1 = document.createElement('iframe'); document.body.appendChild(f1);");
    CHECK_EQ(page->string("reads(window, 0, f1.contentWindow) + ' ' + reads(window, 1, undefined)"), "true,true,true,true true,true,true,true");
    page->eval("var f2 = document.createElement('iframe'); document.body.appendChild(f2);");
    CHECK_EQ(page->string("reads(window, 1, f2.contentWindow) + ' ' + reads(frames, 0, f1.contentWindow)"), "true,true,true,true true,true,true,true");
}

void test_media_source_rules()
{
    using namespace sashfold::test::webm;
    auto const base64 = [](Bytes const& bytes) { return base64_encode(bytes); };
    auto const cluster = [](int track, std::initializer_list<int> times) {
        Bytes body = element(0xE7, uint_body(0));
        for (int const time : times)
            sashfold::test::webm::append(body, element(0xA3, block(track, std::abs(time), time >= 0 ? 0x80 : 0x00, sashfold::test::webm::text("frame"))));
        return element(0x1F43B675, body);
    };
    auto page = loaded("<!DOCTYPE html><body><video id=v></video></body>");
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    page->eval("var VI = '" + base64(init_segment(true, false)) + "', AI = '" + base64(init_segment(false, true)) + "', VC = '"
        + base64(cluster(1, { 0, -500, 1000, -1500 })) + "', AC = '" + base64(cluster(2, { 0, 500, 1000, 1500, 2000 })) + "';");
    page->eval(R"JS(
        var log = [], updates = 0;
        var take = function () { var s = log.join(' '); log = []; return s; };
        var bytes = function (b) { return Uint8Array.from(atob(b), function (c) { return c.charCodeAt(0); }); };
        var append = function (b, d) { return new Promise(function (r) { b.addEventListener('updateend', r, { once: true }); b.appendBuffer(bytes(d)); }); };
        var v = document.getElementById('v'), ms = new MediaSource(), vb, ab;
        ['progress', 'play', 'playing', 'waiting', 'seeking', 'seeked', 'pause'].forEach(function (t) { v.addEventListener(t, function () { log.push(t); }); });
        v.addEventListener('timeupdate', function () { updates++; });
        ms.addEventListener('sourceopen', function () {
            vb = ms.addSourceBuffer('video/webm; codecs="vp9"');
            ab = ms.addSourceBuffer('audio/webm; codecs="opus"');
            append(vb, VI).then(function () { return append(ab, AI); }).then(function () { return append(vb, VC); })
                .then(function () { return append(ab, AC); }).then(function () { log.push('appended'); });
        }, { once: true });
        v.src = URL.createObjectURL(ms);
        // play() before the selection ran: the promise waits for the data.
        v.play().then(function () { log.push('resolved'); }, function (e) { log.push('rejected ' + e.name); });
    )JS");
    CHECK_EQ(page->string("take() + ' ' + v.paused"), " false");
    pump();
    // Four appends inside one moment: progress once, throttled to 350 ms;
    // playback begins as soon as the buffers cover the start.
    CHECK_EQ(page->string("take()"), "play waiting progress resolved appended playing");
    page->eval("v.pause();");
    pump();
    CHECK_EQ(page->string("take()"), "pause");
    page->clock += 400;
    page->eval(R"JS(
        ['updatestart', 'update', 'updateend', 'abort'].forEach(function (t) { vb.addEventListener(t, function () { log.push(t); }); });
        vb.appendBuffer(bytes(VC));
        vb.abort();
    )JS");
    pump();
    CHECK_EQ(page->string("take()"), "updatestart abort updateend");
    // Video buffered to 2 s, audio to 2.5 s: the latest frame begins at 2 s.
    CHECK_EQ(page->string("ms.duration = 2.2; '' + ms.duration"), "2.5");
    CHECK(page->throws("ms.duration = 1.9").starts_with("InvalidStateError"));
    page->eval("v.play();");
    pump();
    CHECK_EQ(page->string("take()"), "play playing");
    page->eval("v.currentTime = 2.3;");
    pump();
    CHECK_EQ(page->string("take() + ' ' + v.readyState"), "seeking waiting 1");
    page->eval("v.currentTime = 0;");
    pump();
    CHECK_EQ(page->string("take()"), "seeking seeked playing");
    page->clock += 2500;
    pump();
    CHECK_EQ(page->string("v.currentTime + ' ' + take()"), "2 waiting");
    int const updates = static_cast<int>(page->number("updates"));
    page->clock += 600;
    pump();
    CHECK_EQ(page->number("updates"), updates);
    page->eval("v.currentTime = 1;");
    page->clock += 300;
    pump();
    CHECK(page->number("updates") > updates);
}

// Muted from the start, a stream with sound opens no speakers: its time is
// the clock's. Unmuted while it plays, it opens them, and the sound is heard
// from where playback has come.
void test_muted_playback_opens_no_speakers()
{
    std::filesystem::path const fixture = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "tiny-opus-celt.webm";
    std::ifstream in(fixture, std::ios::binary);
    std::vector<std::uint8_t> const opus_stream { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    std::vector<float> heard;
    int devices = 0;
    double* clock = nullptr;
    bindings::HostHooks hooks;
    hooks.open_audio = [&heard, &devices, &clock](platform::AudioFormat const& format, std::string&) {
        devices++;
        return platform::open_virtual_audio(format, [&clock] { return *clock; },
            [&heard](std::span<float const> samples) { heard.insert(heard.end(), samples.begin(), samples.end()); });
    };
    auto page = std::make_unique<Page>("<!DOCTYPE html><body><audio id=a muted></audio></body>", "https://example.test/dir/page.html", std::move(hooks));
    clock = &page->clock;
    page->load();
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    page->eval("var OI = '" + base64_encode(opus_stream) + "';");
    page->eval(R"JS(
        var a = document.getElementById('a'), ms = new MediaSource();
        ms.addEventListener('sourceopen', function () {
            var sb = ms.addSourceBuffer('audio/webm; codecs="opus"');
            sb.addEventListener('updateend', function () { ms.endOfStream(); }, { once: true });
            sb.appendBuffer(Uint8Array.from(atob(OI), function (c) { return c.charCodeAt(0); }));
        }, { once: true });
        a.src = URL.createObjectURL(ms);
    )JS");
    pump();
    page->eval("a.play();");
    pump();
    page->clock += 400;
    pump();
    CHECK_EQ(devices, 0);
    CHECK_EQ(page->number("Math.round(a.currentTime * 1000)"), 400);
    page->eval("a.muted = false;");
    page->clock += 100;
    pump();
    CHECK_EQ(devices, 1);
    // What is left of the second, and not what was passed over in silence.
    CHECK(heard.size() >= 48000u * 2u * 4u / 10u && heard.size() <= 48000u * 2u * 65u / 100u);
    page->clock += 1500;
    pump();
    CHECK_EQ(page->string("String(a.ended)"), "true");
    CHECK_EQ(page->realm->stats().uncaught_errors, 0);
}

// A frame's sound goes where the page's does: to the host's device, and only
// where the reader has not turned the site's sound off.
void test_frame_sound_is_the_pages()
{
    for (int const said : { 1, -1 }) {
        int devices = 0;
        bindings::HostHooks hooks;
        hooks.open_audio = [&devices](platform::AudioFormat const& format, std::string&) {
            devices++;
            return platform::open_virtual_audio(format, [] { return 0.0; });
        };
        hooks.site_permission = [said](std::string_view permission) { return permission == "autoplay" ? said : 0; };
        hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                                   auto const&...) -> std::optional<bindings::FrameDocument> {
            dom::Attr const* const srcdoc = iframe.find_attribute("srcdoc");
            if (!srcdoc)
                return std::nullopt;
            bindings::FrameDocument answer;
            answer.bytes.assign(srcdoc->value.begin(), srcdoc->value.end());
            answer.url = *net::parse_url("about:srcdoc");
            answer.origin = base;
            answer.srcdoc = true;
            if (policy)
                answer.policy = *policy;
            return answer;
        };
        Page page("<!DOCTYPE html><body><iframe srcdoc=\"<!DOCTYPE html><p>frame</p>\"></iframe></body>", "https://example.test/dir/page.html", std::move(hooks));
        page.load();
        for (int i = 0; i < 100 && page.realm->run_pending(); ++i) { }
        page.eval("var heard = new (frames[0].AudioContext)();");
        for (int i = 0; i < 100 && page.realm->run_pending(); ++i) { }
        CHECK_EQ(page.string("heard.state"), said > 0 ? "running" : "suspended");
        CHECK_EQ(devices, said > 0 ? 1 : 0);
        page.eval("heard.close();");
    }
}

// A MediaSource's sound, decoded as it plays: a real Opus stream (a second
// of a 440 Hz sine, made by ffmpeg in CELT alone) appended by the page,
// played into a device that lets the test listen to every sample it was
// given. The device hears at half the page clock's pace, so that the
// element's time — which is what has been heard, as a browser's is its
// sound card's — cannot be mistaken for the page clock's.
void test_media_source_plays_its_sound()
{
    std::filesystem::path const fixture = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "tiny-opus-celt.webm";
    std::ifstream in(fixture, std::ios::binary);
    std::vector<std::uint8_t> const opus_stream { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    CHECK(opus_stream.size() > 1000);

    std::vector<float> heard;
    int devices = 0;
    double* clock = nullptr;
    bindings::HostHooks hooks;
    hooks.open_audio = [&heard, &devices, &clock](platform::AudioFormat const& format, std::string&) {
        devices++;
        return platform::open_virtual_audio(format, [&clock] { return *clock / 2; },
            [&heard](std::span<float const> samples) { heard.insert(heard.end(), samples.begin(), samples.end()); });
    };
    auto page = std::make_unique<Page>("<!DOCTYPE html><body><audio id=a></audio></body>", "https://example.test/dir/page.html", std::move(hooks));
    clock = &page->clock;
    page->load();
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    page->eval("var OI = '" + base64_encode(opus_stream) + "';");
    page->eval(R"JS(
        var log = [];
        var a = document.getElementById('a'), ms = new MediaSource();
        ['playing', 'ended', 'seeked'].forEach(function (t) { a.addEventListener(t, function () { log.push(t); }); });
        ms.addEventListener('sourceopen', function () {
            var sb = ms.addSourceBuffer('audio/webm; codecs="opus"');
            sb.addEventListener('updateend', function () { ms.endOfStream(); log.push('appended'); }, { once: true });
            sb.appendBuffer(Uint8Array.from(atob(OI), function (c) { return c.charCodeAt(0); }));
        }, { once: true });
        a.src = URL.createObjectURL(ms);
    )JS");
    pump();
    CHECK_EQ(page->string("log.join(' ') + ' ' + a.readyState"), "appended 4");
    page->eval("a.play();");
    pump();
    CHECK_EQ(page->string("log.join(' ')"), "appended playing");
    page->eval("log = [];");
    page->clock += 500;
    pump();
    // A quarter of a second heard in half a second of the page's: the time
    // is where the sound is, and the device was given the whole second at
    // once, as far ahead as it takes.
    CHECK_EQ(devices, 1);
    CHECK_EQ(page->number("Math.round(a.currentTime * 1000)"), 250);
    CHECK(heard.size() >= 48000u * 2u * 9u / 10u);
    // What it was given is the tone: 440 cycles a second cross zero 880
    // times, and at the level it was made (ffmpeg's sine is an eighth of
    // full scale, a mean square of 1/128), not a whisper of noise.
    std::size_t crossings = 0;
    double energy = 0;
    std::size_t const from = 48000 / 4;
    std::size_t const to = 48000 * 3 / 4;
    for (std::size_t i = from; i < to && 2 * i + 2 < heard.size(); ++i) {
        float const now = heard[2 * i];
        float const next = heard[2 * i + 2];
        if ((now < 0) != (next < 0))
            crossings++;
        energy += static_cast<double>(now) * static_cast<double>(now);
    }
    CHECK(crossings >= 420 && crossings <= 460);
    double const mean_square = energy / static_cast<double>(to - from);
    CHECK(mean_square > 0.006 && mean_square < 0.0095);
    // It plays out to the end of the stream and says so.
    page->clock += 2000;
    pump();
    pump();
    CHECK_EQ(page->string("log.join(' ') + ' ' + a.ended + ' ' + (a.currentTime === a.duration)"), "ended true true");
    // A seek starts the sound again where it lands, a little before so the
    // decoder settles, and throws the settling away.
    std::size_t const before = heard.size();
    page->eval("log = []; a.currentTime = 0.5; a.play();");
    pump();
    page->clock += 200;
    pump();
    // The whole stream went out the first time. From the seek, what lies
    // after half a second by the container's own times does, the pre-roll
    // thrown away: decoding starts in the frame 80 ms back, which this file
    // stamps 0.401 s (ffmpeg rounds the codec delay into every block after
    // the first), so 20 frames of 960 samples and 99 ms of the 21st are not
    // played, two channels each.
    CHECK_EQ(heard.size() - before, before - 2u * (20u * 960u + 4752u));
    CHECK_EQ(page->string("log.join(' ') + ' ' + (Math.round(a.currentTime * 10) / 10)"), "seeked playing 0.6");
    CHECK_EQ(page->realm->stats().uncaught_errors, 0);
}

// A video as pages write one: nothing but markup. The parser puts it in, and
// it chooses its file, loads it and plays, with no script asking anything of
// it (HTML §4.8.11.5). What was asked of the host is the evidence.
void test_media_loads_from_markup()
{
    std::filesystem::path const fixture = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "vp9-144p.webm";
    std::ifstream in(fixture, std::ios::binary);
    std::vector<std::uint8_t> const film { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    std::filesystem::path const sound_fixture = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "tiny-opus.webm";
    std::ifstream sound_in(sound_fixture, std::ios::binary);
    std::vector<std::uint8_t> const sound { std::istreambuf_iterator<char>(sound_in), std::istreambuf_iterator<char>() };
    CHECK(film.size() > 1000 && sound.size() > 100);
    auto const made = [&](std::string_view markup, bindings::HostHooks hooks = {}) {
        hooks.open_video = [](std::string const&, std::span<std::uint8_t const>, std::string&) {
            return std::make_shared<media::VideoPipeline>(std::make_unique<test::TestAccelerator>());
        };
        hooks.open_audio = [](platform::AudioFormat const&, std::string& why) -> std::unique_ptr<platform::AudioDevice> {
            why = "none here";
            return nullptr;
        };
        auto page = std::make_unique<Page>(markup, "https://example.test/dir/page.html", std::move(hooks));
        net::FetchResponse served;
        served.status = 200;
        served.body = film;
        page->responses["https://example.test/dir/film.webm"] = served;
        served.body = sound;
        page->responses["https://example.test/dir/sound.webm"] = served;
        return page;
    };
    auto const pump = [](Page& page) {
        for (int i = 0; i < 200 && page.realm->run_pending(); ++i) { }
    };
    auto const asked = [](Page const& page) {
        std::string all;
        for (std::string const& line : page.requests)
            all += line.substr(line.rfind('/') + 1) + ";";
        return all;
    };
    constexpr std::string_view log_script = "<script>var log = [];"
                                            "['loadstart', 'loadedmetadata', 'play', 'suspend', 'error', 'pause'].forEach(function (t) {"
                                            " document.addEventListener(t, function (e) { log.push((e.target.id || e.target.localName) + '.' + t); }, true); });</script>";

    // A src, and nothing said by a script after it.
    {
        auto page = made("<!DOCTYPE html><video id=v src=film.webm autoplay muted></video>");
        page->load();
        pump(*page);
        CHECK_EQ(asked(*page), "film.webm;");
        CHECK_EQ(page->string("v.readyState + ' ' + v.paused + ' ' + v.videoWidth"), "4 false 256");
    }
    // <source> children: one of a type nothing here plays and one whose media
    // query does not match are never asked for, one that is not there fails,
    // each with an error of its own; the next plays.
    {
        auto page = made(std::string("<!DOCTYPE html>") + std::string(log_script)
            + "<video id=v autoplay muted>\n<source id=a src=a.ogv type='video/ogg'><source id=b src=b.webm media='(max-width: 1px)'>"
              "<source id=c src=gone.webm><source id=d src=film.webm type='video/webm; codecs=\"vp9\"'><source id=e src=never.webm>text</video>");
        page->load();
        pump(*page);
        CHECK_EQ(asked(*page), "gone.webm;film.webm;");
        CHECK_EQ(page->string("log.join(' ')"), "v.loadstart a.error b.error c.error v.loadedmetadata v.play");
        CHECK_EQ(page->string("v.currentSrc + ' ' + v.error + ' ' + v.paused"), "https://example.test/dir/film.webm null false");
    }
    // All fail: the element waits, and one put in after them is loaded.
    {
        auto page = made("<!DOCTYPE html><video id=v><source src=gone.webm></video>");
        page->load();
        pump(*page);
        CHECK_EQ(page->string("v.networkState + ' ' + v.readyState"), "3 0");
        page->eval("var s = document.createElement('source'); s.src = 'film.webm'; v.appendChild(s);");
        pump(*page);
        CHECK_EQ(asked(*page), "gone.webm;film.webm;");
        CHECK_EQ(page->number("v.readyState"), 4);
    }
    // Put in by a script's markup; in a document that is not shown, nothing
    // is loaded.
    {
        auto page = made("<!DOCTYPE html><div id=d></div>");
        page->load();
        page->eval("new DOMParser().parseFromString('<video src=hidden.webm></video>', 'text/html');"
                   "d.innerHTML = '<p><video id=v><source src=film.webm></video></p>';");
        pump(*page);
        CHECK_EQ(asked(*page), "film.webm;");
    }
    // preload="none" asks for nothing until it is played.
    {
        auto page = made(std::string("<!DOCTYPE html>") + std::string(log_script) + "<video id=v src=film.webm preload=none muted></video>");
        page->load();
        pump(*page);
        CHECK_EQ(asked(*page), "");
        CHECK_EQ(page->string("log.join(' ') + ' ' + v.networkState"), "v.loadstart v.suspend 1");
        page->eval("v.play();");
        pump(*page);
        CHECK_EQ(asked(*page), "film.webm;");
        CHECK_EQ(page->string("v.readyState + ' ' + v.paused"), "4 false");
    }
    // Sound does not start itself before the reader has acted on the page;
    // muted, or in a tab opened on the file, it does.
    for (int which = 0; which < 4; ++which) {
        bindings::HostHooks hooks;
        hooks.user_activation = [which] { return which == 1; };
        hooks.media_document = which == 2;
        auto page = made(which == 3 ? "<!DOCTYPE html><audio id=a src=sound.webm autoplay muted></audio>" : "<!DOCTYPE html><audio id=a src=sound.webm autoplay></audio>",
            std::move(hooks));
        page->load();
        pump(*page);
        CHECK_EQ(page->string("a.readyState + ' ' + a.paused"), which == 0 ? "4 true" : "4 false");
    }
    // A file whose first frame is stamped after nought is there from its
    // beginning all the same: it starts, and plays past the gap.
    {
        auto page = made("<!DOCTYPE html><video id=v src=late.webm autoplay muted></video>");
        net::FetchResponse late;
        late.status = 200;
        late.body = film;
        // The first cluster's time (EBML 0xE7, one byte or two) moved on by
        // 120 of the file's milliseconds.
        std::uint8_t const cluster[] = { 0x1F, 0x43, 0xB6, 0x75 };
        auto at = std::search(late.body.begin(), late.body.end(), std::begin(cluster), std::end(cluster));
        at = std::find(at, late.body.end(), std::uint8_t { 0xE7 });
        CHECK(at != late.body.end() && at + 2 < late.body.end());
        if (at == late.body.end())
            return;
        *(at + 1 + (*(at + 1) & 0x7F)) = 120;
        page->responses["https://example.test/dir/late.webm"] = late;
        page->load();
        pump(*page);
        CHECK_EQ(page->string("v.readyState + ' ' + v.paused + ' ' + (v.buffered.length && v.buffered.start(0))"), "4 false 0");
        page->clock += 60;
        pump(*page);
        CHECK(page->number("v.currentTime") > 0.04);
    }
    // Taken out of the document it is paused; moved within it, it plays on.
    {
        auto page = made(std::string("<!DOCTYPE html>") + std::string(log_script) + "<div id=one><video id=v src=film.webm autoplay muted></video></div><div id=two></div>");
        page->load();
        pump(*page);
        page->eval("two.appendChild(v);");
        pump(*page);
        CHECK_EQ(page->string("String(v.paused)"), "false");
        page->eval("var kept = v; kept.remove();");
        pump(*page);
        CHECK_EQ(page->string("String(kept.paused)"), "true");
    }
    // A long file on a server that gives it in parts: with enough to begin
    // the element holds, and it fetches on once played.
    {
        std::vector<std::string> ranges;
        std::vector<std::function<void()>> answers;
        constexpr std::uint64_t total = std::uint64_t { 64 } << 20;
        bindings::HostHooks hooks;
        hooks.fetch_in_background = [&](net::Url const&, net::ResourceRequest const& request, net::RequestGuard const&, std::function<void(net::FetchResult const&)> done) {
            std::string range;
            for (net::Header const& header : request.headers) {
                if (header.name == "Range")
                    range = header.value.substr(6);
            }
            ranges.push_back(range);
            answers.push_back([&film, range, done = std::move(done)] {
                std::uint64_t const from = std::stoull(range);
                std::uint64_t const to = std::stoull(range.substr(range.find('-') + 1));
                net::FetchResponse response;
                response.status = 206;
                response.headers.push_back({ "Content-Range", "bytes " + range + "/" + std::to_string(total) });
                // The film, then an element readers skip (EBML Void) for the
                // rest of the file.
                response.body.assign(static_cast<std::size_t>(to - from + 1), 0);
                if (from == 0) {
                    std::copy(film.begin(), film.end(), response.body.begin());
                    std::uint8_t const skipped[] = { 0xEC, 0x08, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF };
                    std::copy(std::begin(skipped), std::end(skipped), response.body.begin() + static_cast<std::ptrdiff_t>(film.size()));
                    response.body[film.size() + 1] = 0x01; // an eight-byte length
                    for (int i = 0; i < 7; ++i)
                        response.body[film.size() + 2 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((total - film.size() - 9) >> (8 * (6 - i)));
                }
                done(net::FetchResult { std::move(response), "" });
            });
            return true;
        };
        auto page = made("<!DOCTYPE html><video id=v src=film.webm muted></video>", std::move(hooks));
        page->load();
        auto const turn = [&] {
            pump(*page);
            std::vector<std::function<void()>> const now = std::exchange(answers, {});
            for (std::function<void()> const& answer : now)
                answer();
            pump(*page);
        };
        for (int i = 0; i < 6; ++i)
            turn();
        std::size_t const before = ranges.size();
        CHECK(before >= 1 && before <= 3);
        CHECK(page->number("v.readyState") >= 3);
        CHECK_EQ(page->number("v.networkState"), 1);
        page->eval("v.play();");
        for (int i = 0; i < 3; ++i)
            turn();
        CHECK(ranges.size() >= before + 2);
        // (Each part begins where the last ended.)
        for (std::size_t i = 1; i < ranges.size(); ++i)
            CHECK_EQ(std::stoull(ranges[i]), std::stoull(ranges[i - 1].substr(ranges[i - 1].find('-') + 1)) + 1);
    }
}

// A MediaSource's video, shown as it plays: the element's picture is the
// frame due at its position, one bitmap written again as the frames come
// (on the machine's video hardware; without it there is no picture, and
// the test says so). The page's clock here is virtual, faster than
// pictures are made, so each step waits for them as a --render does.
void test_media_source_shows_its_video()
{
    std::filesystem::path const fixture = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "vp9-144p.webm";
    std::ifstream in(fixture, std::ios::binary);
    std::vector<std::uint8_t> const video_stream { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    CHECK(video_stream.size() > 1000);
    std::string why;
    bool const hardware = media::Vp9Accelerator::open(why) != nullptr;

    auto page = std::make_unique<Page>("<!DOCTYPE html><body><video id=v></video></body>", "https://example.test/dir/page.html");
    page->load();
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    page->eval("var VI = '" + base64_encode(video_stream) + "';");
    page->eval(R"JS(
        var log = [];
        var v = document.getElementById('v'), ms = new MediaSource();
        ['resize', 'playing', 'seeked'].forEach(function (t) { v.addEventListener(t, function () { log.push(t); }); });
        ms.addEventListener('sourceopen', function () {
            var sb = ms.addSourceBuffer('video/webm; codecs="vp9"');
            sb.addEventListener('updateend', function () { ms.endOfStream(); log.push('appended'); }, { once: true });
            sb.appendBuffer(Uint8Array.from(atob(VI), function (c) { return c.charCodeAt(0); }));
        }, { once: true });
        v.src = URL.createObjectURL(ms);
    )JS");
    pump();
    CHECK_EQ(page->string("log.join(' ') + ' ' + v.readyState + ' ' + v.videoWidth + 'x' + v.videoHeight"), "appended resize 4 256x144");
    page->eval("v.play();");
    pump();
    page->realm->settle_video(3000);
    std::vector<bindings::VideoFrame> const first = page->realm->video_frames();
    if (!hardware) {
        std::cerr << "test_bindings: no VP9 hardware here (" << why << "); the video's pictures are not tested\n";
        CHECK(first.empty());
        return;
    }
    CHECK_EQ(first.size(), 1u);
    if (first.size() != 1)
        return;
    dom::Attr const* const id = first[0].element ? first[0].element->find_attribute("id") : nullptr;
    CHECK(first[0].element && first[0].element->is_html("video") && id && id->value == "v");
    CHECK(first[0].bitmap && first[0].bitmap->width() == 256 && first[0].bitmap->height() == 144);
    // testsrc2's top left corner is its dark counter panel, not the white a
    // bitmap starts as.
    CHECK(first[0].bitmap && first[0].bitmap->pixels()[0] < 128);
    CHECK(first[0].frames >= 1u);

    // Half a second on, newer frames have been written into the same bitmap.
    page->clock += 500;
    pump();
    page->realm->settle_video(3000);
    std::vector<bindings::VideoFrame> const later = page->realm->video_frames();
    CHECK_EQ(later.size(), 1u);
    if (later.size() == 1) {
        CHECK(later[0].bitmap == first[0].bitmap);
        CHECK_EQ(later[0].shape, first[0].shape);
        CHECK(later[0].frames > first[0].frames);
    }
    // Paused and sought back, the picture is the one at the new position.
    page->eval("log = []; v.pause(); v.currentTime = 0.1;");
    pump();
    page->clock += 20;
    pump();
    page->realm->settle_video(3000);
    std::vector<bindings::VideoFrame> const sought = page->realm->video_frames();
    CHECK(sought.size() == 1 && later.size() == 1 && sought[0].frames > later[0].frames);
    CHECK_EQ(page->string("log.join(' ') + ' ' + v.currentTime"), "seeked 0.1");
    // A new load forgets the picture.
    page->eval("v.removeAttribute('src'); v.load();");
    pump();
    CHECK(page->realm->video_frames().empty());
    CHECK_EQ(page->realm->stats().uncaught_errors, 0);
}

// Where the host shows the pictures, playback waits after play() for the
// first picture, as browsers preroll: a decoder slow to start (200 ms for
// its first frame here) does not make the clock run ahead of the pictures,
// so the first shown is the stream's first and the position is still at it.
void test_playback_waits_for_the_first_picture()
{
    std::filesystem::path const fixture = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "vp9-144p.webm";
    std::ifstream in(fixture, std::ios::binary);
    std::vector<std::uint8_t> const video_stream { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    CHECK(video_stream.size() > 1000);
    using steady = std::chrono::steady_clock;
    bindings::HostHooks hooks;
    hooks.video_layers = true;
    hooks.open_video = [](std::string const&, std::span<std::uint8_t const>, std::string&) {
        return std::make_shared<media::VideoPipeline>(std::make_unique<test::TestAccelerator>(false, std::chrono::milliseconds(200)));
    };
    auto page = std::make_unique<Page>("<!DOCTYPE html><body><video id=v></video></body>", "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    auto const began = steady::now();
    double const clock_began = page->clock;
    auto const turn = [&] {
        page->clock = clock_began + std::chrono::duration<double, std::milli>(steady::now() - began).count();
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    page->eval("var VI = '" + base64_encode(video_stream) + "';");
    page->eval(R"JS(
        var v = document.getElementById('v'), ms = new MediaSource();
        ms.addEventListener('sourceopen', function () {
            var sb = ms.addSourceBuffer('video/webm; codecs="vp9"');
            sb.addEventListener('updateend', function () { ms.endOfStream(); }, { once: true });
            sb.appendBuffer(Uint8Array.from(atob(VI), function (c) { return c.charCodeAt(0); }));
        }, { once: true });
        v.src = URL.createObjectURL(ms);
    )JS");
    turn();
    CHECK_EQ(page->number("v.readyState"), 4);
    page->eval("v.play();");
    std::shared_ptr<media::ShownPicture const> first;
    for (int i = 0; i < 2000 && !first; ++i) {
        turn();
        std::vector<bindings::VideoFrame> const frames = page->realm->video_frames();
        if (frames.size() == 1 && frames[0].layer)
            first = frames[0].layer->shown();
        if (!first)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(first != nullptr);
    if (!first)
        return;
    CHECK_EQ(first->time_ns, 0);
    // (The turn that saw the picture may come a frame or two after it.)
    CHECK(page->number("v.currentTime") < 0.1);
}

// A video whose pictures the host shows itself (HostHooks::video_layers):
// the element hands the host the pipeline the pictures come from, and the
// pictures keep coming due by the element's clock while the page does
// nothing at all — its thread kept, as a heavy page's scripts keep it. The
// page's clock is the machine's here, as it is in a window.
void test_a_video_the_host_shows()
{
    std::filesystem::path const fixture = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "vp9-144p.webm";
    std::ifstream in(fixture, std::ios::binary);
    std::vector<std::uint8_t> const video_stream { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    CHECK(video_stream.size() > 1000);
    using steady = std::chrono::steady_clock;
    char const* const script = R"JS(
        var v = document.getElementById('v'), ms = new MediaSource();
        ms.addEventListener('sourceopen', function () {
            var sb = ms.addSourceBuffer('video/webm; codecs="vp9"');
            sb.addEventListener('updateend', function () { ms.endOfStream(); }, { once: true });
            sb.appendBuffer(Uint8Array.from(atob(VI), function (c) { return c.charCodeAt(0); }));
        }, { once: true });
        v.src = URL.createObjectURL(ms);
    )JS";
    for (bool const layers : { true, false }) {
        bindings::HostHooks hooks;
        hooks.video_layers = layers;
        // (A decoder of the test's own, every picture flat white: the
        // machine's video hardware is not what is tested here.)
        hooks.open_video = [](std::string const&, std::span<std::uint8_t const>, std::string&) { return std::make_shared<media::VideoPipeline>(std::make_unique<test::TestAccelerator>()); };
        auto page = std::make_unique<Page>("<!DOCTYPE html><body><video id=v></video></body>", "https://example.test/dir/page.html", std::move(hooks));
        page->load();
        auto const began = steady::now();
        double const clock_began = page->clock;
        // The page's clock follows the machine's, and the page takes a turn.
        auto const turn = [&] {
            page->clock = clock_began + std::chrono::duration<double, std::milli>(steady::now() - began).count();
            for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
        };
        page->eval("var VI = '" + base64_encode(video_stream) + "';");
        page->eval(script);
        turn();
        CHECK_EQ(page->number("v.readyState"), 4);
        page->eval("v.play();");
        std::vector<bindings::VideoFrame> frames;
        for (int i = 0; i < 1000 && frames.empty(); ++i) {
            turn();
            frames = page->realm->video_frames();
            if (frames.empty())
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK_EQ(frames.size(), 1u);
        if (frames.size() != 1)
            return;
        CHECK(frames[0].bitmap && frames[0].bitmap->width() == 32 && frames[0].bitmap->height() == 18);
        if (!layers) {
            // The page paints its own video: no layer, the pictures in its bitmap.
            CHECK(frames[0].layer == nullptr);
            CHECK(frames[0].bitmap->pixels()[0] == 255);
            continue;
        }
        CHECK(frames[0].layer != nullptr);
        if (!frames[0].layer)
            return;
        CHECK(frames[0].layer->follows());
        // The page is busy for four tenths of a second: nothing of it runs.
        // Whoever shows the video asks the pipeline, and gets a new picture
        // about every thirtieth of a second.
        std::shared_ptr<media::ShownPicture const> const before = frames[0].layer->show();
        CHECK(before != nullptr);
        std::uint64_t serial = before ? before->serial : 0;
        std::uint64_t const first_serial = serial;
        int pictures = 0;
        std::int64_t last_ns = before ? before->time_ns : 0;
        auto const busy_from = steady::now();
        while (steady::now() - busy_from < std::chrono::milliseconds(400)) {
            std::shared_ptr<media::ShownPicture const> const shown = frames[0].layer->show();
            if (shown && shown->serial != serial) {
                serial = shown->serial;
                last_ns = shown->time_ns;
                ++pictures;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // Twelve pictures come due in four tenths of a second of a stream
        // that has thirty a second — or as many as the stream had left,
        // where a slow machine took most of its one second to get here. A
        // machine that wakes this thread late passes a picture over now
        // and then; most of them are still seen, and the last is the one
        // due as the four tenths end.
        double const first_seconds = before ? static_cast<double>(before->time_ns) / 1e9 : 0;
        double const left = std::min(0.4, 29.0 / 30.0 - first_seconds);
        double const moved = static_cast<double>(last_ns) / 1e9 - first_seconds;
        CHECK(pictures <= 13);
        CHECK(pictures >= static_cast<int>(left * 30.0 * 0.6) - 1);
        CHECK(moved > left - 0.120 && moved < 0.4 + 0.040);
        // The page comes back, and its own account agrees: the position is
        // where the pictures are, and it has counted the pictures shown
        // while it was away.
        turn();
        std::vector<bindings::VideoFrame> const after = page->realm->video_frames();
        CHECK_EQ(after.size(), 1u);
        if (after.size() == 1) {
            CHECK(after[0].bitmap == frames[0].bitmap);
            CHECK(after[0].frames >= frames[0].frames + static_cast<std::uint64_t>(pictures));
            CHECK(after[0].frames >= serial - first_serial);
        }
        // (At the picture last seen or a little on: the turn itself takes
        // time, more on a slow machine, and the video does not wait for it.)
        double const position = page->number("v.currentTime");
        CHECK(position > static_cast<double>(last_ns) / 1e9 - 0.005 && position < static_cast<double>(last_ns) / 1e9 + 0.250);
        // The element's own bitmap is only the picture's size until
        // something reads it: a canvas that draws the video gets the
        // picture as it is shown.
        page->eval("var c = document.createElement('canvas'); c.width = 32; c.height = 18;"
                   "var x = c.getContext('2d'); x.drawImage(v, 0, 0); var px = x.getImageData(4, 4, 1, 1).data;");
        CHECK_EQ(page->string("px[0] + ' ' + px[1] + ' ' + px[2] + ' ' + px[3]"), "255 255 255 255");
        // Paused, the clock stands, and so do the pictures.
        page->eval("v.pause();");
        turn();
        std::shared_ptr<media::ShownPicture const> const held = frames[0].layer->show();
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        std::shared_ptr<media::ShownPicture const> const still = frames[0].layer->show();
        CHECK(held && still && held->serial == still->serial);
        CHECK_EQ(page->realm->stats().uncaught_errors, 0);
    }
}

// A rate other than one is not played through the speakers, which play at
// one rate only: the position then goes by the clock, at that rate — it
// does not stand where the sound stopped — and the sound takes up again
// from where that has brought it when the rate is one again.
void test_a_rate_that_is_not_one_moves_the_position()
{
    std::filesystem::path const fixture = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "tiny-opus-celt.webm";
    std::ifstream in(fixture, std::ios::binary);
    std::vector<std::uint8_t> const opus_stream { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    CHECK(opus_stream.size() > 1000);
    double* clock = nullptr;
    bindings::HostHooks hooks;
    hooks.open_audio = [&clock](platform::AudioFormat const& format, std::string&) {
        return platform::open_virtual_audio(format, [&clock] { return *clock; });
    };
    auto page = std::make_unique<Page>("<!DOCTYPE html><body><audio id=a></audio></body>", "https://example.test/dir/page.html", std::move(hooks));
    clock = &page->clock;
    page->load();
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    page->eval("var OI = '" + base64_encode(opus_stream) + "';");
    page->eval(R"JS(
        var a = document.getElementById('a'), ms = new MediaSource();
        ms.addEventListener('sourceopen', function () {
            var sb = ms.addSourceBuffer('audio/webm; codecs="opus"');
            sb.addEventListener('updateend', function () { ms.endOfStream(); }, { once: true });
            sb.appendBuffer(Uint8Array.from(atob(OI), function (c) { return c.charCodeAt(0); }));
        }, { once: true });
        a.src = URL.createObjectURL(ms);
    )JS");
    pump();
    page->eval("a.play();");
    pump();
    page->clock += 200;
    pump();
    CHECK_EQ(page->number("Math.round(a.currentTime * 1000)"), 200);
    // Twice as fast for a fifth of a second: four tenths further on.
    page->eval("a.playbackRate = 2;");
    pump();
    page->clock += 200;
    pump();
    CHECK_EQ(page->number("Math.round(a.currentTime * 1000)"), 600);
    // At one again: on from there, by what is heard.
    page->eval("a.playbackRate = 1;");
    pump();
    page->clock += 100;
    pump();
    CHECK_EQ(page->number("Math.round(a.currentTime * 1000)"), 700);
    CHECK_EQ(page->realm->stats().uncaught_errors, 0);
}

// A sound file played by the element itself: fetched, read, and moved
// through by the clock. No machine running this has a sound server it may
// open, so what is measured here is the element's own account of playing —
// the events, the position, the ranges — which is the same account it gives
// when the speakers are real.
void test_a_sound_file_plays()
{
    // Half a second of quiet, at eight thousand frames a second: a RIFF
    // header, the format, and the samples.
    auto const put16 = [](std::string& out, unsigned value) {
        out.push_back(static_cast<char>(value & 0xFF));
        out.push_back(static_cast<char>((value >> 8) & 0xFF));
    };
    auto const put32 = [&put16](std::string& out, unsigned value) {
        put16(out, value & 0xFFFF);
        put16(out, value >> 16);
    };
    unsigned const rate = 8000;
    unsigned const frames = 4000; // half a second
    std::string wav = "RIFF";
    put32(wav, 36 + frames * 2);
    wav += "WAVEfmt ";
    put32(wav, 16);
    put16(wav, 1); // whole numbers
    put16(wav, 1); // one channel
    put32(wav, rate);
    put32(wav, rate * 2);
    put16(wav, 2);
    put16(wav, 16);
    wav += "data";
    put32(wav, frames * 2);
    for (unsigned i = 0; i < frames; ++i)
        put16(wav, 0);

    auto page = loaded("<!DOCTYPE html><body><audio id=a></audio></body>");
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    net::FetchResponse response;
    response.status = 200;
    response.status_text = "OK";
    response.headers.push_back(net::Header { "Content-Type", "audio/wav" });
    response.body.assign(wav.begin(), wav.end());
    page->responses["https://example.test/dir/tone.wav"] = response;
    net::FetchResponse missing;
    missing.status = 404;
    missing.status_text = "Not Found";
    page->responses["https://example.test/dir/gone.wav"] = missing;
    net::FetchResponse nonsense = response;
    nonsense.body = { 'n', 'o', 't', ' ', 'a', ' ', 'w', 'a', 'v' };
    page->responses["https://example.test/dir/nonsense.wav"] = nonsense;

    page->eval(R"JS(
        var log = [];
        var take = function () { var s = log.join(' '); log = []; return s; };
        var ranges = function (r) { var s = ''; for (var i = 0; i < r.length; i++) s += '[' + r.start(i) + ',' + r.end(i) + ')'; return s; };
        var a = document.getElementById('a');
        ['loadstart', 'loadedmetadata', 'durationchange', 'loadeddata', 'canplay', 'canplaythrough', 'play', 'playing',
            'pause', 'ended', 'seeking', 'seeked', 'emptied'].forEach(function (t) { a.addEventListener(t, function () { log.push(t); }); });
        a.addEventListener('error', function () { log.push('error ' + a.error.code + ' ' + a.networkState); });
        var updates = 0;
        a.addEventListener('timeupdate', function () { updates++; });
        a.src = 'tone.wav';
        var at_once = a.networkState + ' ' + a.readyState;
    )JS");
    CHECK_EQ(page->string("at_once"), "3 0"); // no source chosen yet, nothing known
    CHECK_EQ(page->string("a.networkState + ' ' + a.readyState"), "2 0"); // chosen as the script ended, and on its way
    pump();
    CHECK_EQ(page->string("take()"), "loadstart loadedmetadata durationchange loadeddata canplay canplaythrough");
    CHECK_EQ(page->string("a.duration + ' ' + a.readyState + ' ' + a.networkState + ' ' + a.paused"), "0.5 4 1 true");
    CHECK_EQ(page->string("ranges(a.buffered) + ' ' + ranges(a.seekable) + ' ' + ranges(a.played)"), "[0,0.5) [0,0.5) ");
    CHECK_EQ(page->string("[a.canPlayType('audio/wav'), a.canPlayType('audio/wav; codecs=1'), a.canPlayType('audio/wav; codecs=\"mp3\"')].join('|')"),
        "maybe|probably|");

    // Playing moves the position with the clock, a tenth of a second at a time.
    page->eval("a.play().then(function () { log.push('resolved'); });");
    pump();
    CHECK_EQ(page->string("take()"), "resolved play playing");
    page->clock += 100;
    pump();
    CHECK(std::abs(page->number("a.currentTime") - 0.1) < 0.001);
    page->clock += 100;
    pump();
    CHECK(std::abs(page->number("a.currentTime") - 0.2) < 0.001);
    CHECK_EQ(page->string("a.paused + ' ' + a.ended + ' ' + take()"), "false false ");

    // A seek lands where it was asked and says so.
    page->eval("a.currentTime = 0.4;");
    CHECK(page->boolean("a.seeking"));
    pump();
    CHECK_EQ(page->string("a.currentTime + ' ' + a.seeking + ' ' + take()"), "0.4 false seeking seeked");

    // It runs out at the end, pauses itself, and says what it played.
    page->clock += 200;
    pump();
    CHECK_EQ(page->string("a.currentTime + ' ' + a.ended + ' ' + a.paused + ' ' + take()"), "0.5 true true pause ended");
    CHECK_EQ(page->string("ranges(a.played)"), "[0,0.2)[0.4,0.5)");
    CHECK(page->number("updates") >= 2);

    // Playing again from the end starts over.
    page->eval("a.play();");
    pump();
    CHECK_EQ(page->string("a.currentTime + ' ' + a.ended + ' ' + a.paused"), "0 false false");

    // What cannot be fetched, and what is fetched but is of no kind we read.
    page->eval("a.src = 'gone.wav'; take();");
    pump();
    CHECK_EQ(page->string("take() + ' ' + a.readyState + ' ' + a.duration"), "emptied loadstart error 4 3 0 NaN");
    page->eval("a.src = 'nonsense.wav'; take();");
    pump();
    CHECK_EQ(page->string("take()"), "emptied loadstart error 4 3");
    // And a fresh element of its own, so that nothing above is what makes it work.
    page->eval(R"JS(
        var b = document.createElement('audio');
        b.addEventListener('canplaythrough', function () { log.push('b ready ' + b.duration); });
        b.src = 'tone.wav';
    )JS");
    pump();
    CHECK_EQ(page->string("take()"), "b ready 0.5");
}

// An MP3 by itself: found by its first bytes, timed by its frames, its
// length from the encoder's frame count, and heard through the speakers at
// the level ffmpeg decodes it to (resampled from 44.1 kHz, so compared by
// energy, not sample by sample). Then canPlayType's answers for it.
void test_an_mp3_file_plays()
{
    std::filesystem::path const folder = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "mp3";
    auto read = [](std::filesystem::path const& path) {
        std::ifstream in(path, std::ios::binary);
        return std::vector<std::uint8_t> { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    };
    std::vector<std::uint8_t> const mp3 = read(folder / "joint-44k.mp3");
    std::vector<std::uint8_t> const truth_bytes = read(folder / "joint-44k.f32");
    CHECK(mp3.size() > 1000 && truth_bytes.size() > 1000);
    std::vector<float> truth(truth_bytes.size() / 4);
    std::memcpy(truth.data(), truth_bytes.data(), truth.size() * 4);

    std::vector<float> heard;
    double* clock = nullptr;
    bindings::HostHooks hooks;
    hooks.open_audio = [&heard, &clock](platform::AudioFormat const& format, std::string&) {
        return platform::open_virtual_audio(format, [&clock] { return *clock / 2; },
            [&heard](std::span<float const> samples) { heard.insert(heard.end(), samples.begin(), samples.end()); });
    };
    auto page = std::make_unique<Page>("<!DOCTYPE html><body><audio id=a></audio></body>", "https://example.test/dir/page.html", std::move(hooks));
    clock = &page->clock;
    page->load();
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    net::FetchResponse response;
    response.status = 200;
    response.status_text = "OK";
    response.headers.push_back(net::Header { "Content-Type", "audio/mpeg" });
    response.body = mp3;
    page->responses["https://example.test/dir/tone.mp3"] = response;
    page->eval(R"JS(
        var log = [];
        var a = document.getElementById('a');
        ['loadedmetadata', 'canplaythrough', 'playing', 'ended'].forEach(function (t) { a.addEventListener(t, function () { log.push(t); }); });
        a.addEventListener('error', function () { log.push('error ' + a.error.code); });
        a.src = 'tone.mp3';
    )JS");
    pump();
    CHECK_EQ(page->string("log.join(' ') + ' ' + a.readyState"), "loadedmetadata canplaythrough 4");
    // 21 frames of 1152 samples at 44.1 kHz, as the Xing frame counts them.
    CHECK_EQ(page->number("Math.round(a.duration * 10000)"), 5486);
    page->eval("log = []; a.play();");
    pump();
    page->clock += 2000;
    pump();
    pump();
    CHECK_EQ(page->string("log.join(' ') + ' ' + a.ended"), "playing ended true");
    // What was heard carries the file's sound at its level: its energy over
    // time (the sum of squares over the rate, which the resampling keeps)
    // within a tenth of ffmpeg's decoding's. The whole of each is summed, as
    // ours still holds the encoder's delay that ffmpeg takes off.
    double heard_energy = 0, truth_energy = 0;
    std::size_t const heard_frames = heard.size() / 2;
    CHECK(heard_frames > 48000 / 2);
    for (std::size_t i = 0; i < heard_frames; ++i)
        heard_energy += static_cast<double>(heard[2 * i]) * static_cast<double>(heard[2 * i]);
    for (std::size_t i = 0; i < truth.size() / 2; ++i)
        truth_energy += static_cast<double>(truth[2 * i]) * static_cast<double>(truth[2 * i]);
    double const ratio = (heard_energy / 48000) / (truth_energy / 44100);
    CHECK(ratio > 0.9 && ratio < 1.1);

    CHECK_EQ(page->string(R"JS(['audio/mpeg', 'audio/mp3', 'audio/mpeg; codecs="mp3"', 'audio/mpeg; codecs="opus"', 'audio/mp4; codecs="mp4a.6B"',
        'audio/mp4; codecs="mp4a.69"', 'audio/aac', 'audio/aac; codecs="mp4a.40.2"', 'audio/aac; codecs="mp3"', 'audio/flac', 'audio/x-flac', 'audio/mp4; codecs="flac"', 'audio/ogg', 'audio/ogg; codecs="vorbis"',
        'audio/ogg; codecs="opus"', 'audio/ogg; codecs=flac', 'audio/ogg; codecs="theora"', 'video/ogg', 'audio/webm; codecs="vorbis"'].map(function (t) { return a.canPlayType(t); }).join('|'))JS"),
        "probably|probably|probably||probably|probably|probably|probably||probably|probably|probably|maybe|probably|probably|probably|||probably");
    // Not to a source buffer (its byte stream makes the timestamps itself).
    CHECK(!page->boolean("MediaSource.isTypeSupported('audio/mpeg')"));
    CHECK_EQ(page->realm->stats().uncaught_errors, 0);
}

// Web Audio offline: a constant source through a gain to the destination,
// rendered whole by startRendering — the start at its frame (0.001 s is
// frame 44.1, so the first frame played is 45), the value the gain makes,
// the buffer's shape, the context closed after; and decodeAudioData of an
// MP3 into an AudioBuffer at the context's rate.
void test_web_audio_offline()
{
    auto page = loaded("<!DOCTYPE html><body></body>");
    auto const pump = [&page] {
        for (int i = 0; i < 200 && page->realm->run_pending(); ++i) { }
    };
    page->eval(R"JS(
        var result = 'pending', states = [];
        var ctx = new OfflineAudioContext(1, 256, 44100);
        ctx.onstatechange = function () { states.push(ctx.state); };
        var source = ctx.createConstantSource();
        source.offset.value = 0.5;
        var gain = new GainNode(ctx, { gain: 2 });
        source.connect(gain).connect(ctx.destination);
        source.start(0.001);
        ctx.startRendering().then(function (b) {
            var d = b.getChannelData(0);
            result = [b.length, b.numberOfChannels, b.sampleRate, d[44], d[45], d[255], ctx.state].join();
        });
    )JS");
    pump();
    CHECK_EQ(page->string("result"), "256,1,44100,0,1,1,closed");
    CHECK_EQ(page->string("states.join()"), "running,closed");
    CHECK_EQ(page->string("[typeof AudioContext, typeof AudioParam.prototype.setValueAtTime, gain.gain.defaultValue, gain.numberOfInputs].join()"),
        "function,function,1,1");
    // Errors the specification names.
    CHECK_EQ(page->string("try { gain.connect(gain, 3); 'no' } catch (e) { e.name }"), "IndexSizeError");
    CHECK_EQ(page->string("try { new OfflineAudioContext(1, 0, 44100); 'no' } catch (e) { e.name }"), "NotSupportedError");

    std::filesystem::path const fixture = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "mp3" / "joint-44k.mp3";
    std::ifstream in(fixture, std::ios::binary);
    std::vector<std::uint8_t> const mp3 { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    page->eval("var MP = '" + base64_encode(mp3) + "';");
    page->eval(R"JS(
        var decoded = 'pending';
        var bytes = Uint8Array.from(atob(MP), function (c) { return c.charCodeAt(0); });
        var c2 = new OfflineAudioContext(2, 128, 48000);
        c2.decodeAudioData(bytes.buffer).then(function (b) {
            var peak = 0, d = b.getChannelData(0);
            for (var i = 0; i < d.length; i++) peak = Math.max(peak, Math.abs(d[i]));
            decoded = [b.numberOfChannels, b.sampleRate, Math.round(b.duration * 100), peak > 0.1, bytes.buffer.byteLength].join();
        }, function (e) { decoded = 'error ' + e.name; });
    )JS");
    for (int i = 0; i < 50 && page->string("decoded") == "pending"; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        pump();
    }
    // 21 frames less LAME's delay and padding: 0.5 s at 44.1 kHz, as 48 kHz.
    CHECK_EQ(page->string("decoded"), "2,48000,50,true,0");
    CHECK_EQ(page->realm->stats().uncaught_errors, 0);
}

// The IDL attributes reflected from content attributes (HTML §2.6.1). Every
// kind of reflection is here with the cases that tell it from a plain string:
// the state an enumerated attribute is in, the rules for reading a number out
// of an attribute, the numbers a setter refuses, and the ones it replaces
// with the attribute's default.
// An attribute's node is a Node: what a Node has is there to be asked, and
// answers as one that lies in no tree.
void test_an_attribute_is_a_node()
{
    auto page = loaded("<!DOCTYPE html><p id=p title=Words class=a>x</p>");
    page->eval("var p = document.getElementById('p'); var title = p.getAttributeNode('title'); var copy = title.cloneNode(true);");
    CHECK_EQ(page->string("(title instanceof Node) + ':' + (title instanceof Attr) + ':' + (Object.getPrototypeOf(Attr.prototype) === Node.prototype)"),
        "true:true:true");
    CHECK_EQ(page->string("title.nodeType + ':' + title.nodeName + ':' + title.nodeValue + ':' + title.textContent"), "2:title:Words:Words");
    CHECK_EQ(page->string("String(title.parentNode) + ':' + String(title.firstChild) + ':' + title.hasChildNodes() + ':' + title.isConnected"),
        "null:null:false:false");
    CHECK_EQ(page->string("(title.ownerDocument === document) + ':' + (title.getRootNode() === title) + ':' + title.isSameNode(title) + ':' + title.contains(copy)"),
        "true:true:true:false");
    // A copy has the name and the value, belongs to no element, and is its
    // own: changing it changes nothing of the element's.
    CHECK_EQ(page->string("copy.name + ':' + copy.value + ':' + String(copy.ownerElement) + ':' + (copy === title) + ':' + copy.isEqualNode(title)"),
        "title:Words:null:false:true");
    page->eval("copy.value = 'Other';");
    CHECK_EQ(page->string("p.getAttribute('title') + ':' + copy.value + ':' + copy.isEqualNode(title) + ':' + title.isEqualNode(p.getAttributeNode('class'))"),
        "Words:Other:false:false");
    // And it can be put on another element.
    page->eval("var q = document.createElement('q'); q.setAttributeNode(copy);");
    CHECK_EQ(page->string("q.getAttribute('title') + ':' + (copy.ownerElement === q)"), "Other:true");
}

void test_reflected_attributes()
{
    auto page = loaded("<!DOCTYPE html><body><div id=d></div></body>");

    // An enumerated attribute answers with the keyword of the state it is in,
    // in the keyword's own case. A value that is no keyword, and an absent
    // attribute, are the invalid and missing value defaults — for dir, states
    // with no keyword at all, which read as the empty string.
    page->eval("var d = document.getElementById('d');");
    CHECK_EQ(page->string("d.dir"), "");
    CHECK_EQ(page->string("d.setAttribute('dir', 'RTL'), d.dir"), "rtl");
    CHECK_EQ(page->string("d.setAttribute('dir', 'sideways'), d.dir"), "");
    // The setter writes the value as given, keyword or not.
    CHECK_EQ(page->string("d.dir = 'LTR', d.getAttribute('dir')"), "LTR");
    CHECK(page->boolean("d.dir === 'ltr'"));
    // Every element has one, including an element with no interface of its own.
    CHECK(page->boolean("var u = document.createElement('nosuchelement');"
                        "u.setAttribute('dir', 'auto'), u.dir === 'auto' && u.inputMode === '' && u.enterKeyHint === ''"));
    // An enumerated attribute whose states include one with no keyword reads
    // as null there, and null written removes the attribute.
    CHECK(page->boolean("var img = document.createElement('img'); img.crossOrigin === null"));
    CHECK(page->boolean("img.setAttribute('crossorigin', ''), img.crossOrigin === 'anonymous'"));
    CHECK(page->boolean("img.setAttribute('crossorigin', 'USE-CREDENTIALS'), img.crossOrigin === 'use-credentials'"));
    CHECK(page->boolean("img.crossOrigin = null, !img.hasAttribute('crossorigin') && img.crossOrigin === null"));
    CHECK(page->boolean("img.decoding === 'auto' && (img.setAttribute('decoding', 'sync'), img.decoding === 'sync')"));

    // The rules for parsing integers: leading whitespace and a sign are
    // allowed, trailing text is ignored, and anything else — or a value out of
    // the IDL type's range — leaves the default.
    CHECK(page->boolean("var li = document.createElement('li'); li.value === 0"));
    CHECK(page->boolean("li.setAttribute('value', ' \\t\\n+12px'), li.value === 12"));
    CHECK(page->boolean("li.setAttribute('value', '-7'), li.value === -7"));
    CHECK(page->boolean("li.setAttribute('value', '\\u00a07'), li.value === 0")); // not ASCII whitespace
    CHECK(page->boolean("li.setAttribute('value', '2147483648'), li.value === 0"));
    CHECK(page->boolean("li.setAttribute('value', '2147483647'), li.value === 2147483647"));
    // The setter takes WebIDL's long of the value: out of range it wraps.
    CHECK_EQ(page->string("li.value = 2147483648, li.getAttribute('value')"), "-2147483648");
    CHECK_EQ(page->string("li.value = 1.9, li.getAttribute('value')"), "1");

    // An unsigned long parses as a non-negative integer, has the attribute's
    // own default, and on setting takes the default for anything out of range.
    CHECK(page->boolean("var c = document.createElement('canvas'); c.width === 300 && c.height === 150"));
    CHECK(page->boolean("c.setAttribute('width', '-1'), c.width === 300"));
    CHECK(page->boolean("c.setAttribute('width', '640'), c.width === 640"));
    CHECK_EQ(page->string("c.width = 4294967295, c.getAttribute('width')"), "300");
    CHECK_EQ(page->string("c.width = '-0', c.getAttribute('width')"), "0");

    // Limited to non-negative numbers: a negative set is an IndexSizeError,
    // and the default with no attribute is -1.
    CHECK(page->boolean("var t = document.createElement('textarea'); t.maxLength === -1"));
    CHECK(page->boolean("t.setAttribute('maxlength', '5'), t.maxLength === 5"));
    CHECK_EQ(page->string("try { t.maxLength = -1; 'no throw'; } catch (e) { e.name; }"), "IndexSizeError");
    CHECK(page->boolean("t.getAttribute('maxlength') === '5'"));
    // Limited to greater than zero: a zero set throws for an input's size,
    // and takes the default for a textarea's rows and cols.
    CHECK(page->boolean("var i = document.createElement('input'); i.size === 20"));
    CHECK(page->boolean("i.setAttribute('size', '0'), i.size === 20"));
    CHECK_EQ(page->string("try { i.size = 0; 'no throw'; } catch (e) { e.name; }"), "IndexSizeError");
    CHECK(page->boolean("t.rows === 2 && t.cols === 20"));
    CHECK_EQ(page->string("t.cols = 0, t.getAttribute('cols')"), "20");
    CHECK_EQ(page->string("t.rows = 8, t.getAttribute('rows')"), "8");

    // Clamped on reading, not on writing: a cell spans at least one column
    // and at most a thousand, and may span no rows at all.
    CHECK(page->boolean("var td = document.createElement('td'); td.colSpan === 1 && td.rowSpan === 1"));
    CHECK(page->boolean("td.setAttribute('colspan', '0'), td.colSpan === 1"));
    CHECK(page->boolean("td.setAttribute('colspan', '4000'), td.colSpan === 1000"));
    CHECK(page->boolean("td.setAttribute('rowspan', '0'), td.rowSpan === 0"));
    CHECK(page->boolean("td.setAttribute('rowspan', 'nine'), td.rowSpan === 1"));

    // The rules for parsing floating-point number values, limited to numbers
    // greater than zero: a value that is not is the default, and setting one
    // leaves the attribute alone.
    CHECK(page->boolean("var p = document.createElement('progress'); p.max === 1"));
    CHECK(page->boolean("p.setAttribute('max', '2.5e1'), p.max === 25"));
    CHECK(page->boolean("p.setAttribute('max', '.5'), p.max === 0.5"));
    CHECK(page->boolean("p.setAttribute('max', '-3'), p.max === 1"));
    CHECK(page->boolean("p.setAttribute('max', '1.8e308'), p.max === 1"));
    CHECK_EQ(page->string("p.max = 4, p.max = -1, p.getAttribute('max')"), "4");
    CHECK_EQ(page->string("try { p.max = Infinity; 'no throw'; } catch (e) { e.name; }"), "TypeError");

    // [LegacyNullToEmptyString]: null written to one of these writes the
    // empty string, where any other attribute would write "null".
    CHECK_EQ(page->string("document.body.bgColor = null, document.body.getAttribute('bgcolor')"), "");
    CHECK_EQ(page->string("d.title = null, d.getAttribute('title')"), "null");

    // A form's action, and a submit button's, read as the document's own URL
    // when the attribute is absent or empty; any other URL is resolved.
    CHECK_EQ(page->string("var f = document.createElement('form'); f.action"), "https://example.test/dir/page.html");
    CHECK_EQ(page->string("i.formAction"), "https://example.test/dir/page.html");
    CHECK_EQ(page->string("i.formAction = 'there', i.formAction"), "https://example.test/dir/there");
    CHECK_EQ(page->string("i.getAttribute('formaction')"), "there");

    // The document reflects two of its elements' attributes: dir is the root
    // element's, and the colours are the body's.
    CHECK_EQ(page->string("document.dir"), "");
    CHECK_EQ(page->string("document.documentElement.setAttribute('dir', 'RTL'), document.dir"), "rtl");
    CHECK_EQ(page->string("document.dir = 'ltr', document.documentElement.getAttribute('dir')"), "ltr");
    CHECK_EQ(page->string("document.bgColor = 'red', document.body.getAttribute('bgcolor')"), "red");
    CHECK_EQ(page->string("document.body.setAttribute('text', 'blue'), document.fgColor"), "blue");

    CHECK_EQ(page->console, "");
    page.reset();
}

// Media Source Extensions over the media element: a page feeds two
// SourceBuffers a WebM stream written here, and the element's buffered
// ranges, ready state, events, play promise and clock follow — the clock
// being the test's own, so every position is exact.
void test_media_source_and_the_media_element()
{
    using namespace sashfold::test::webm;
    auto const base64 = [](Bytes const& bytes) { return base64_encode(bytes); };
    auto const cluster = [](int track, std::initializer_list<int> times) {
        Bytes body = element(0xE7, uint_body(0));
        for (int const time : times)
            sashfold::test::webm::append(body, element(0xA3, block(track, std::abs(time), time >= 0 ? 0x80 : 0x00, sashfold::test::webm::text("frame"))));
        return element(0x1F43B675, body);
    };
    auto page = loaded("<!DOCTYPE html><body><video id=v></video></body>");
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    // Video: key frames at 0 and 1 s, a frame every half second to 2 s.
    // Audio: a frame every half second to 2.5 s, which is the Info's duration.
    page->eval("var VI = '" + base64(init_segment(true, false)) + "', AI = '" + base64(init_segment(false, true)) + "', VC = '"
        + base64(cluster(1, { 0, -500, 1000, -1500 })) + "', AC = '" + base64(cluster(2, { 0, 500, 1000, 1500, 2000 })) + "';");
    page->eval(R"JS(
        var log = [];
        var take = function () { var s = log.join(' '); log = []; return s; };
        var bytes = function (b) { return Uint8Array.from(atob(b), function (c) { return c.charCodeAt(0); }); };
        var ranges = function (r) { var s = ''; for (var i = 0; i < r.length; i++) s += '[' + r.start(i) + ',' + r.end(i) + ')'; return s; };
        var watch = function (video, name) {
            ['loadstart', 'durationchange', 'loadedmetadata', 'resize', 'loadeddata', 'canplay', 'canplaythrough', 'play', 'playing', 'waiting',
                'pause', 'ended', 'seeking', 'seeked', 'emptied'].forEach(function (t) { video.addEventListener(t, function () { log.push(name + t); }); });
            video.addEventListener('error', function () { log.push(name + 'error ' + video.error.code + ' ' + video.networkState); });
        };
        var append = function (b, d) { return new Promise(function (r) { b.addEventListener('updateend', r, { once: true }); b.appendBuffer(bytes(d)); }); };
        var v = document.getElementById('v'), ms = new MediaSource(), vb, ab;
        watch(v, '');
        ['sourceopen', 'sourceended', 'sourceclose'].forEach(function (t) { ms.addEventListener(t, function () { log.push(t); }); });
        ms.addEventListener('sourceopen', function () {
            vb = ms.addSourceBuffer('video/webm; codecs="vp9"');
            ab = ms.addSourceBuffer('audio/webm; codecs="opus"');
            append(vb, VI).then(function () { return append(ab, AI); }).then(function () { return append(vb, VC); })
                .then(function () { return append(ab, AC); }).then(function () { log.push('appended'); });
        }, { once: true });
    )JS");
    CHECK_EQ(page->string("ms.readyState + ' ' + ms.duration + ' ' + v.readyState + ' ' + v.networkState + ' ' + v.duration + ' ' + v.paused"), "closed NaN 0 0 NaN true");
    // The source is attached when the resource selection runs, once the
    // script is done: until then the element has no source and the
    // MediaSource is still closed (HTML §4.8.11.5 awaits a stable state).
    page->eval("v.src = URL.createObjectURL(ms); var at_once = ms.readyState + ' ' + v.networkState + ' ' + v.currentSrc;");
    CHECK_EQ(page->string("at_once"), "closed 3 ");
    pump();
    CHECK_EQ(page->string("ms.readyState + ' ' + (v.currentSrc === v.src)"), "open true");
    CHECK_EQ(page->string("take()"), "loadstart sourceopen durationchange resize loadedmetadata appended loadeddata canplay");
    CHECK_EQ(page->string("ranges(vb.buffered) + ' ' + ranges(ab.buffered) + ' ' + ranges(v.buffered) + ' ' + ranges(v.seekable)"), "[0,2) [0,2.5) [0,2) [0,2.5)");
    CHECK_EQ(page->string("v.readyState + ' ' + v.duration + ' ' + v.videoWidth + 'x' + v.videoHeight + ' ' + ms.sourceBuffers.length + ' ' + ms.activeSourceBuffers.length"), "3 2.5 320x180 2 2");
    CHECK(page->boolean("ms.sourceBuffers[0] === vb && ms.activeSourceBuffers[1] === ab && ms.sourceBuffers[2] === undefined"));
    // A buffer at work refuses a second append.
    CHECK_EQ(page->string("var r = ''; vb.appendBuffer(bytes(VC)); try { vb.appendBuffer(bytes(VC)); } catch (e) { r = e.name + ' ' + vb.updating; } r"), "InvalidStateError true");
    pump();
    CHECK_EQ(page->string("ranges(vb.buffered) + ' ' + vb.updating + take()"), "[0,2) false");

    // Playing: the promise, then the events; the position is the clock's.
    page->eval("v.play().then(function () { log.push('resolved'); });");
    pump();
    CHECK_EQ(page->string("take()"), "resolved play playing");
    page->clock += 1000;
    pump();
    CHECK_EQ(page->number("v.currentTime"), 1.0);
    // It runs out of pictures at 2 s and waits there.
    page->clock += 2000;
    pump();
    CHECK_EQ(page->string("v.currentTime + ' ' + v.readyState + ' ' + v.paused + ' ' + take()"), "2 2 false waiting");
    // The end of the stream: the shorter track counts as reaching the
    // longer's end, and playback carries on to it.
    page->eval("ms.endOfStream();");
    pump();
    CHECK_EQ(page->string("ms.readyState + ' ' + ranges(v.buffered) + ' ' + v.readyState + ' ' + take()"), "ended [0,2.5) 4 sourceended canplay playing canplaythrough");
    page->clock += 1000;
    pump();
    CHECK_EQ(page->string("v.currentTime + ' ' + v.ended + ' ' + v.paused + ' ' + ranges(v.played) + ' ' + take()"), "2.5 true true [0,2.5) pause ended");
    // Seeking back.
    page->eval("v.currentTime = 1;");
    CHECK(page->boolean("v.seeking"));
    pump();
    CHECK_EQ(page->string("v.currentTime + ' ' + v.seeking + ' ' + v.ended + ' ' + take()"), "1 false false seeking seeked");
    // Removing the first second reopens the source; the pictures from the
    // key frame at 1 s stay.
    page->eval("vb.remove(0, 1);");
    pump();
    CHECK_EQ(page->string("ms.readyState + ' ' + ranges(vb.buffered) + ' ' + ranges(v.buffered) + ' ' + take()"), "open [1,2) [1,2) sourceopen");
    // A removed buffer answers nothing more.
    CHECK_EQ(page->string("ms.removeSourceBuffer(ab); var r = ms.sourceBuffers.length + ' '; try { ab.buffered; } catch (e) { r += e.name; } r"), "1 InvalidStateError");
    // Loading something else lets the source go.
    // (Removing src alone reloads nothing.)
    page->eval("v.removeAttribute('src');");
    pump();
    CHECK_EQ(page->string("ms.readyState + take()"), "open");
    page->eval("v.load();");
    pump();
    CHECK_EQ(page->string("ms.readyState + ' ' + ms.sourceBuffers.length + ' ' + v.readyState + ' ' + v.duration + ' ' + take()"), "closed 0 0 NaN sourceclose emptied");

    // What the engine says it plays: VP9, VP8 and Opus in WebM, H.264 in MP4,
    // and a stream it could not is refused by its parameters (here PQ, HDR's
    // transfer function, which is not tone mapped).
    CHECK_EQ(page->string(R"JS([ 'video/webm; codecs="vp9"', 'video/webm; codecs="vp09.00.10.08"', 'audio/webm; codecs="opus"', 'video/webm; codecs="vp9, opus"',
        'video/webm', 'video/webm; codecs="vp09.02.51.10.01.09.16.09.00"', 'video/webm; codecs="vp8"', 'audio/webm; codecs="vp9"',
        'video/mp4; codecs="avc1.42E01E"', 'video/webm; codecs="vp9"; width=3840; height=2160; framerate=60; bitrate=26523399; eotf=bt709',
        'video/webm; codecs="vp9"; width=99999', 'video/webm; codecs="vp9"; framerate=9999', 'audio/webm; codecs="opus"; channels=99',
        'video/webm; codecs="vp9"; eotf=catavision', 'video/webm; codecs="vp9"; decode-to-texture=nope', 'video/webm; codecs="vp9"; cryptoblockformat=subsample',
        'video/webm; codecs=""' ].map(function (t) { return MediaSource.isTypeSupported(t) ? 'y' : 'n'; }).join(''))JS"),
        "yyyyynynyynnnnnnn");
    // H.264 by profile: Baseline, Main, High, High 10, High 4:2:2, High 4:4:4
    // Predictive (and High 10 Intra, constraint_set3), CAVLC 4:4:4 Intra and
    // the bare names; not Extended, Scalable Baseline or Multiview High.
    CHECK_EQ(page->string(R"JS([ 'avc1.42E01E', 'avc1.4D401F', 'avc1.640028', 'avc3.64001F', 'avc1', 'avc1.6E0028', 'avc1.7A0028', 'avc1.F4001E',
        'avc1.58A01E', 'avc1.6', 'avc1.zz0028', 'avc1.2C001E', 'avc1.6E1028', 'avc1.530028', 'avc1.760028' ].map(function (c) {
            return MediaSource.isTypeSupported('video/mp4; codecs="' + c + '"') ? 'y' : 'n'; }).join(''))JS"),
        "yyyyyyyynnnyynn");
    // VP9 by profile, depth and sampling: profile 2 at 10 and 12 bits,
    // profile 1 at 4:4:4 and 3 at 4:2:2; not profile 0 deeper than 8 bits,
    // nor profile 1 at 4:2:0, nor HLG, nor an unknown matrix.
    CHECK_EQ(page->string(R"JS([ 'vp09.02.10.10', 'vp09.02.10.12.01.09.01.09.00', 'vp09.01.20.08.03', 'vp09.03.20.10.02', 'vp09.00.10.10',
        'vp09.01.20.08.01', 'vp09.02.10.10.01.09.18.09.00', 'vp09.00.10.08.01.01.01.04', 'vp09.04.10.08' ].map(function (c) {
            return MediaSource.isTypeSupported('video/webm; codecs="' + c + '"') ? 'y' : 'n'; }).join(''))JS"),
        "yyyynnnnn");
    CHECK_EQ(page->string("[v.canPlayType('video/webm; codecs=\"vp9\"'), v.canPlayType('audio/webm'), v.canPlayType('video/mp4')].join('|')"), "probably|maybe|maybe");
    CHECK_EQ(page->string("var r = ''; try { new MediaSource().addSourceBuffer('video/webm'); } catch (e) { r = e.name; } r"), "InvalidStateError");

    // A stream that is not WebM: the buffer's error, the source ended, the
    // element's load failed.
    page->eval(R"JS(
        var v2 = document.createElement('video'), ms2 = new MediaSource();
        watch(v2, 'v2 ');
        ms2.addEventListener('sourceopen', function () {
            var b = ms2.addSourceBuffer('video/webm');
            b.addEventListener('error', function () { log.push('buffer error'); });
            b.appendBuffer(new Uint8Array([0, 0, 0, 1]));
        });
        ms2.addEventListener('sourceended', function () { log.push('ms2 ' + ms2.readyState); });
        v2.src = URL.createObjectURL(ms2);
    )JS");
    pump();
    CHECK_EQ(page->string("take()"), "v2 loadstart buffer error ms2 ended v2 error 4 3");
    // A source that is no MediaSource, and a URL revoked before it is used.
    page->eval(R"JS(
        var v3 = document.createElement('video');
        watch(v3, 'v3 ');
        v3.src = 'movie.mp4';
        v3.play().catch(function (e) { log.push('play ' + e.name); });
        var v4 = document.createElement('video'), gone = URL.createObjectURL(new MediaSource());
        watch(v4, 'v4 ');
        URL.revokeObjectURL(gone);
        v4.src = gone;
    )JS");
    pump();
    CHECK_EQ(page->string("take()"), // play() before the choice: the element starts (play, waiting) and the
        // promise waits for the choice, which fails once the fetch does. Both
        // fetches are begun before either can fail: a source that is no
        // MediaSource is really asked for.
        "v3 play v3 waiting v3 loadstart play NotSupportedError v4 loadstart v3 error 4 3 v4 error 4 3");
}

// XPath over the documents a page has: names in and out of namespaces, the
// order of what is found, resolvers that throw, and iterators gone stale.
// A page sends its reader on by a <meta> or by the header it came with, once
// it has loaded and its time is up; never to a script.
void test_declarative_refresh()
{
    auto page = loaded("<!DOCTYPE html><meta http-equiv=refresh content=\"2; URL='next.html'\"><meta http-equiv=refresh content='0; other.html'>");
    page->realm->run_pending();
    CHECK(page->navigations.empty());
    page->clock += 2100;
    page->realm->run_pending();
    CHECK(page->navigations.size() == 1 && page->navigations.back().serialize() == "https://example.test/dir/next.html");

    Page with_header("<!DOCTYPE html><meta http-equiv=refresh content='0; other.html'><p>x");
    with_header.realm->refresh_after_load("0;url=first.html");
    with_header.load();
    with_header.realm->run_pending();
    CHECK(with_header.navigations.size() == 1 && with_header.navigations.back().serialize() == "https://example.test/dir/first.html");

    auto script = loaded("<!DOCTYPE html><meta http-equiv=refresh content='0; javascript:window.ran = 1'><meta http-equiv=refresh content='soon'>");
    script->clock += 100;
    script->realm->run_pending();
    CHECK(script->navigations.empty());
    CHECK(script->boolean("window.ran === undefined"));

    // One a script adds later counts too.
    auto later = loaded("<!DOCTYPE html><p>x");
    later->eval("var m = document.createElement('meta'); m.httpEquiv = 'refresh'; m.content = '0; url=late.html'; document.head.append(m);");
    later->clock += 1;
    later->realm->run_pending();
    CHECK(later->navigations.size() == 1 && later->navigations.back().serialize() == "https://example.test/dir/late.html");
}

// A page that changes its history without end is not listened to for a while.
void test_history_changes_are_limited()
{
    auto page = loaded("<!DOCTYPE html><p>x");
    CHECK_EQ(page->string("for (var i = 0; i < 300; i++) history.replaceState(null, '', '?' + i); location.search"), "?199");
    page->clock += 11000;
    CHECK_EQ(page->string("history.replaceState(null, '', '?again'); location.search"), "?again");
}

// A window opened in the page's own engine: its opener, its name, and its end.
void test_opened_windows_in_the_same_engine()
{
    bindings::HostHooks hooks;
    hooks.hosts_windows = true;
    hooks.site_permission = [](std::string_view) { return 1; };
    Page page("<!DOCTYPE html><p>x", "https://example.test/dir/page.html", std::move(hooks));
    page.load();
    page.eval("var w = window.open('about:blank', 'second');");
    CHECK(page.boolean("w !== null && w !== window && w.opener === window && w.top === w"));
    CHECK(page.boolean("w.name === 'second' && window.open('', 'second') === w && w.location.href === 'about:blank'"));
    CHECK(page.boolean("w.document.body.append('hello'); w.document.body.textContent === 'hello'"));
    page.eval("w.close();");
    for (int i = 0; i < 4; ++i)
        page.realm->run_pending();
    CHECK(page.boolean("w.closed"));
}

void test_xpath()
{
    auto page = std::make_unique<Page>("<!DOCTYPE html><ul id=u><li class=a>1<li class=b>2<li class=a>3</ul><div><p>x</p><p>y</p></div><div><p>z</p></div>");
    page->load();
    page->eval("function all(path, node, resolver) { var r = document.evaluate(path, node || document, resolver || null, 7, null), out = []; for (var i = 0; i < r.snapshotLength; i++) out.push(r.snapshotItem(i)); return out; }"
               "function texts(path, node, resolver) { return all(path, node, resolver).map(function (n) { return n.nodeType === 2 ? n.name + '=' + n.value : n.textContent; }).join(); }"
               "function xml(text) { return new DOMParser().parseFromString(text, 'text/xml'); }");
    // A place counted among one parent's children, and one among them all.
    CHECK_EQ(page->string("texts('//p')"), "x,y,z");
    CHECK_EQ(page->string("texts('//p[1]')"), "x,z");
    CHECK_EQ(page->string("texts('(//p)[1]')"), "x");
    CHECK_EQ(page->string("texts('//p[last()]')"), "y,z");
    CHECK_EQ(page->string("texts('//p[count(preceding-sibling::p) + 1]')"), "x,y,z");
    CHECK_EQ(page->string("texts('//p[not(position() = 1)]')"), "y");
    CHECK_EQ(page->string("texts('//li[@class=\"a\"]')"), "1,3");
    CHECK_EQ(page->string("texts('//div//p[. = \"y\"]')"), "y");
    // Attributes are in document order, each after its element.
    CHECK_EQ(page->string("texts('//@class | //@id')"), "id=u,class=a,class=b,class=a");
    CHECK_EQ(page->string("all('//ul | //ul/@id | //ul/li[1]').map(function (n) { return n.nodeName; }).join()"), "UL,id,LI");
    CHECK_EQ(page->string("document.evaluate('string(id(\"u\")/li[2])', document.getElementById('u').attributes[0], null, 2, null).stringValue"), "2");
    // Operators against names: a star is a product only after an operand.
    CHECK(page->boolean("document.evaluate('count(//li) * 2 = 6 and 7 mod 4 * 2 = 6', document, null, 3, null).booleanValue"));
    // Elements of an XML document, in no namespace and in one.
    page->eval("var feed = xml('<feed xmlns:m=\"urn:m\"><item>a</item><m:item>b</m:item><Item>c</Item></feed>');");
    CHECK_EQ(page->string("feed.evaluate('string(//item)', feed, null, 2, null).stringValue + feed.evaluate('count(//item)', feed, null, 1, null).numberValue"), "a1");
    CHECK_EQ(page->string("feed.evaluate('string(//m:item)', feed, feed.documentElement, 2, null).stringValue"), "b");
    // What a resolver throws is reported, and the prefix then has no namespace.
    page->eval("var seen = []; window.addEventListener('error', function (e) { seen.push(e.error && e.error.message || String(e.error)); e.preventDefault(); });");
    CHECK(page->throws("document.evaluate('//q:p', document, function () { throw new Error('mine'); })").starts_with("NamespaceError"));
    CHECK(page->throws("document.evaluate('//q:p', document, {})").starts_with("NamespaceError"));
    CHECK_EQ(page->string("seen.length + seen[0]"), "2mine");
    // An iterator is good until the document's tree, attributes or text change.
    for (char const* const change : { "document.body.append('t')", "document.body.setAttribute('x', 'y')", "document.querySelector('p').firstChild.data = 'w'" }) {
        page->eval("var it = document.evaluate('//li', document, null, 5, null); it.iterateNext();");
        CHECK(page->boolean("it.invalidIteratorState === false"));
        page->eval(change);
        CHECK(page->boolean("it.invalidIteratorState === true"));
        CHECK(page->throws("it.iterateNext()").starts_with("InvalidStateError"));
    }
}

// Documents read from XML, and what their elements say of their namespaces.
void test_xml_documents_and_namespaces()
{
    auto page = std::make_unique<Page>("<!DOCTYPE html><p>x");
    page->load();
    auto const serve = [&](std::string const& path, std::string const& type, std::string const& body) {
        net::FetchResponse response;
        response.status = 200;
        response.headers.push_back({ "Content-Type", type });
        response.body.assign(body.begin(), body.end());
        page->responses["https://example.test/" + path] = response;
    };
    serve("feed", "application/rss+xml", "<rss><channel><link>here</link><T/></channel></rss>");
    serve("bad", "text/xml", "<a><b></a>");
    serve("page", "text/html", "<title>t</title><p>q");
    page->eval("function get(path, type) { var x = new XMLHttpRequest(); x.open('GET', '/' + path); if (type) x.responseType = type; x.send(); return x; }"
               "var feed = get('feed'), bad = get('bad'), html = get('page'), doc = get('page', 'document'), blob = get('feed', 'blob');");
    page->realm->run_pending();
    // An HTML parser would have made the link an empty element.
    CHECK_EQ(page->string("feed.responseXML.querySelector('link').textContent + feed.responseXML.querySelector('T').tagName"), "hereT");
    CHECK(page->boolean("feed.responseXML === feed.responseXML && feed.responseXML instanceof XMLDocument"));
    CHECK_EQ(page->string("feed.responseXML.URL + ' ' + feed.responseXML.contentType"), "https://example.test/feed application/rss+xml");
    CHECK(page->boolean("bad.responseXML === null && html.responseXML === null"));
    CHECK(page->boolean("doc.response === doc.responseXML && doc.response.title === 't' && doc.response instanceof HTMLDocument"));
    CHECK(page->throws("blob.responseXML").starts_with("InvalidStateError"));

    page->eval("var d = new DOMParser().parseFromString('<r xmlns=\"urn:d\" xmlns:p=\"urn:p\"><p:Kid/><img></img></r>', 'application/xml'), kid = d.documentElement.firstChild;");
    CHECK_EQ(page->string("[kid.tagName, kid.localName, kid.prefix, kid.namespaceURI, d.contentType].join()"), "p:Kid,Kid,p,urn:p,application/xml");
    CHECK(page->boolean("d.getElementsByTagName('p:Kid')[0] === kid && d.getElementsByTagName('Kid').length === 0 && kid.cloneNode().tagName === 'p:Kid'"));
    CHECK_EQ(page->string("new XMLSerializer().serializeToString(kid)"), "<p:Kid xmlns:p=\"urn:p\"/>");
    CHECK_EQ(page->string("new XMLSerializer().serializeToString(d)"), "<r xmlns=\"urn:d\" xmlns:p=\"urn:p\"><p:Kid/><img/></r>");
    CHECK_EQ(page->string("new XMLSerializer().serializeToString(new DOMParser().parseFromString('<p:a xmlns:p=\"urn:p\" xmlns=\"urn:d\"><b/><p:c/></p:a>', 'text/xml'))"), "<p:a xmlns=\"urn:d\" xmlns:p=\"urn:p\"><b/><p:c/></p:a>");
    CHECK_EQ(page->string("[kid.lookupNamespaceURI(null), kid.lookupNamespaceURI('p'), kid.lookupNamespaceURI('xml'), kid.lookupPrefix('urn:p'), kid.isDefaultNamespace('urn:d')].join()"),
        "urn:d,urn:p,http://www.w3.org/XML/1998/namespace,p,true");
    CHECK_EQ(page->string("new DOMParser().parseFromString('<a><b></a>', 'text/xml').documentElement.localName"), "parsererror");
    CHECK(page->throws("new DOMParser().parseFromString('<a/>', 'text/plain')").starts_with("TypeError"));
    CHECK(page->boolean("document.createElementNS(null, 'a').namespaceURI === null && document.createElement('DIV').localName === 'div'"));
    CHECK_EQ(page->string("var e = d.createElement('DIV'); e.localName + e.namespaceURI"), "DIVnull");
    CHECK(page->throws("document.createElementNS(null, 'a:b')").starts_with("NamespaceError"));
}

// A fetch whose answer is still on its way when it is aborted is rejected
// then, not when the answer comes; and the answer changes nothing.
void test_an_aborted_fetch_is_rejected_at_once()
{
    std::vector<std::function<void()>> answers;
    bindings::HostHooks hooks;
    hooks.background_on_this_thread = true;
    hooks.fetch_in_background = [&answers](net::Url const& url, net::ResourceRequest const&, net::RequestGuard const&,
                                    std::function<void(net::FetchResult const&)> done) {
        answers.push_back([url, done = std::move(done)] {
            net::FetchResponse response;
            response.status = 200;
            response.final_url = url;
            done(net::FetchResult { std::move(response), "" });
        });
        return true;
    };
    auto page = std::make_unique<Page>("<!DOCTYPE html>", "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    page->eval("var out = [], c = new AbortController(); for (var i = 0; i < 2; ++i) fetch('/slow', { signal: c.signal }).then(function () { out.push('came'); }, function (e) { out.push(e); });"
               "fetch('/other').then(function (r) { out.push(r.status); });");
    pump();
    CHECK_EQ(answers.size(), std::size_t { 3 });
    page->eval("c.signal.onabort = function () { out.push('event'); }; c.abort('enough');");
    CHECK_EQ(page->string("out.join('|')"), "event|enough|enough");
    for (std::function<void()> const& answer : answers)
        answer();
    pump();
    CHECK_EQ(page->string("out.join('|')"), "event|enough|enough|200");
}

// A page's sound is made a moment ahead of what is heard, however much the
// device would take.
void test_a_sound_is_made_a_moment_ahead()
{
    std::atomic<std::size_t> taken { 0 };
    bindings::HostHooks hooks;
    hooks.open_audio = [&taken](platform::AudioFormat const& format, std::string&) {
        return platform::open_virtual_audio(format, [] { return 0.0; }, [&taken](std::span<float const> samples) { taken += samples.size(); });
    };
    auto page = std::make_unique<Page>("<!DOCTYPE html>", "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    page->eval("var a = new AudioContext(); a.resume();");
    for (int i = 0; i < 1000 && taken == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    std::this_thread::sleep_for(std::chrono::milliseconds(100)); // (time for two seconds of it, were they asked for)
    CHECK(page->number("a.currentTime") > 0.04);
    CHECK(page->number("a.currentTime") <= 0.0601);
}

// A page connects and disconnects what is being played while it is played: the
// two are on threads of their own.
void test_a_page_rewires_a_sound_as_it_plays()
{
    auto const began = std::chrono::steady_clock::now();
    std::atomic<std::size_t> taken { 0 };
    bindings::HostHooks hooks;
    hooks.open_audio = [&taken, began](platform::AudioFormat const& format, std::string&) { // (one that is always short of sound)
        return platform::open_virtual_audio(format, [began] { return 1000.0 * std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); },
            [&taken](std::span<float const> samples) { taken += samples.size(); });
    };
    auto page = std::make_unique<Page>("<!DOCTYPE html>", "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    page->eval("var a = new AudioContext(), to = new GainNode(a), from = []; to.connect(a.destination); a.resume();"
               "for (var i = 0; i < 40; ++i) { from.push(new ConstantSourceNode(a)); from[i].start(); }");
    std::size_t rounds = 0;
    for (; std::chrono::steady_clock::now() - began < std::chrono::milliseconds(600) || (taken == 0 && rounds < 100000); ++rounds)
        page->eval("from.forEach(function (one) { one.connect(to); one.connect(to.gain); }); from.forEach(function (one) { one.disconnect(); });");
    CHECK(rounds > 0);
    CHECK(taken > 0);
    page->eval("a.close();");
}

// A document's load event comes after its pictures, those a script made and
// put nowhere too; a lazy one is not waited for.
void test_load_waits_for_pictures()
{
    std::vector<std::pair<std::string, std::function<void()>>> answers;
    bindings::HostHooks hooks;
    hooks.background_on_this_thread = true;
    hooks.fetch_in_background = [&answers](net::Url const& url, net::ResourceRequest const&, net::RequestGuard const&,
                                    std::function<void(net::FetchResult const&)> done) {
        answers.emplace_back(url.serialize_path(), [url, done = std::move(done)] {
            net::FetchResponse response;
            response.status = 404;
            response.final_url = url;
            done(net::FetchResult { std::move(response), "" });
        });
        return true;
    };
    auto page = std::make_unique<Page>("<!DOCTYPE html><script>var out = []; addEventListener('load', function () { out.push('load'); });"
                                       "var loose = new Image(); loose.onerror = function () { out.push('loose'); }; loose.src = '/loose.png';"
                                       "var later = new Image(); later.loading = 'lazy'; later.onerror = function () { out.push('later'); }; later.src = '/later.png';</script>"
                                       "<img loading=lazy src=/lazy.png>",
        "https://example.test/dir/page.html", std::move(hooks));
    page->load();
    auto const pump = [&page] {
        for (int i = 0; i < 100 && page->realm->run_pending(); ++i) { }
    };
    pump();
    CHECK_EQ(page->string("out.join('|')"), "");
    CHECK_EQ(answers.size(), std::size_t { 2 });
    for (auto const& [path, answer] : answers) {
        answer();
        pump();
    }
    CHECK_EQ(page->string("out.join('|')"), "loose|load|later");
}

int main()
{
    // The media pipeline is behind a switch until it decodes; the realms made
    // here are made with it on.
#ifdef _WIN32
    _putenv_s("SASHFOLD_MEDIA", "1");
#else
    setenv("SASHFOLD_MEDIA", "1", 1);
    // No test may open the machine's speakers: the element plays against
    // the clock, which is what it does where there is no sound server.
    setenv("PULSE_SERVER", "unix:/nonexistent/sashfold-tests", 1);
#endif
    test_inline_scripts_run_in_document_order();
    test_script_clock_is_coarse();
    test_wrapper_identity_and_expandos_survive_collection();
    test_tree_mutation_and_serialization();
    test_cdata_sections_and_processing_instructions();
    test_ranges();
    test_a_range_outlives_its_frames_document();
    test_selectors_and_collections();
    test_declarative_refresh();
    test_history_changes_are_limited();
    test_opened_windows_in_the_same_engine();
    test_xpath();
    test_xml_documents_and_namespaces();
    test_attributes_classlist_style_dataset();
    test_typed_numeric_values();
    test_css_supports();
    test_attribute_names_global_this_and_shadow_root();
    test_event_dispatch_order_and_flags();
    test_timers_microtasks_and_the_clock();
    test_the_engine_time_account();
    test_document_ready_states_and_load_events();
    test_frame_load_events();
    test_named_access_on_the_window();
    test_external_deferred_and_skipped_scripts();
    test_module_scripts();
    test_noscript_is_raw_text_with_scripting_on();
    test_document_write_during_parsing();
    test_inserted_scripts_run_and_fragment_scripts_do_not();
    test_session_history();
    test_window_location_url_storage_navigator();
    test_session_storage_outlives_the_document();
    test_uncaught_errors_are_reported_and_counted();
    test_layout_and_style_hooks();
    test_computed_style_restyled_by_its_layout();
    test_a_declaration_block_holds_longhands();
    test_cssom_sheets();
    test_alignment_properties();
    test_element_scrolling();
    test_overflow_of_a_box();
    test_kept_boxes_are_what_a_layout_makes();
    test_small_layouts_stay_small();
    test_offset_parent();
    test_containing_properties();
    test_display_contents_geometry();
    test_form_controls_without_a_host();
    test_dom_parser_and_foreign_documents();
    test_binary_data();
    test_fetch_and_xhr();
    test_fetch_and_xhr_off_the_page_thread();
    test_content_security_policy();
    test_local_storage_areas();
    test_frames_have_realms_of_their_own();
    test_a_frames_window_events_are_its_own();
    test_a_frames_detached_nodes_go_with_it();
    test_messages_between_windows();
    test_a_frames_document_follows_its_iframe();
    test_an_iframe_has_the_initial_about_blank_document();
    test_a_native_of_another_realm_acts_on_its_receiver();
    test_a_window_of_another_origin_shows_little();
    test_document_domain_relaxes_the_same_origin_rule();
    test_frames_inherit_an_opaque_origin();
    test_beacons();
    test_the_origin_interface();
    test_attributes_in_namespaces();
    test_a_frame_navigates();
    test_an_opened_window_and_its_opener();
    test_user_activation_among_frames();
    test_an_opened_window_in_another_process();
    test_an_opener_policy_cuts_the_opener_off();
    test_a_navigable_keeps_its_target_name();
    test_window_open();
    test_form_submission();
    test_every_iframe_has_a_window();
    test_a_frame_has_a_window();
    test_objects_and_embeds_have_windows();
    test_javascript_urls_in_a_page();
    test_javascript_urls_in_frames();
    test_a_frame_reuses_the_initial_about_blank_window();
    test_a_reused_frame_windows_document_animates();
    test_the_sandbox_attribute();
    test_structured_clone_values();
    test_structured_clone_across_realms();
    test_a_message_keeps_what_it_transfers();
    test_platform_objects_and_message_arrivals();
    test_a_frame_measures_itself();
    test_the_computed_appearance();
    test_the_computed_layout_properties();
    test_the_computed_style_with_none_behind_it();
    test_the_computed_style_of_a_pseudo_element();
    test_interface_constructors_make_what_new_target_names();
    test_blob_urls_are_fetched_from_the_store();
    test_import_meta_url_before_its_name_is_known();
    test_import_maps();
    test_an_inserted_script_runs_after_the_script_that_inserted_it();
    test_shadow_trees();
    test_events_through_shadow_trees();
    test_slotted_rules_skip_a_nested_slot();
    test_moving_a_custom_element_disconnects_it();
    test_declarative_shadow_roots();
    test_the_parser_makes_custom_elements();
    test_the_xml_serializer();
    test_text_track_cues();
    test_the_audio_constructor();
    test_interfaces_that_promise();
    test_the_small_things_a_page_asks_for();
    test_rejections_are_events();
    test_interface_receivers();
    test_navigator_objects();
    test_notifications_are_denied();
    test_notifications_with_a_host();
    test_trusted_types();
    test_scripts_that_must_not_run_again();
    test_mutation_observer();
    test_intersection_observer();
    test_custom_elements();
    test_live_collections();
    test_event_interfaces();
    test_data_transfer_items();
    test_reflected_attributes();
    test_media_source_and_the_media_element();
    test_media_element_extras();
    test_indexed_host_objects_by_computed_key();
    test_media_source_rules();
    test_muted_playback_opens_no_speakers();
    test_frame_sound_is_the_pages();
    test_media_source_plays_its_sound();
    test_media_loads_from_markup();
    test_media_source_shows_its_video();
    test_a_video_the_host_shows();
    test_playback_waits_for_the_first_picture();
    test_a_rate_that_is_not_one_moves_the_position();
    test_an_aborted_fetch_is_rejected_at_once();
    test_a_sound_is_made_a_moment_ahead();
    test_a_page_rewires_a_sound_as_it_plays();
    test_load_waits_for_pictures();
    test_a_sound_file_plays();
    test_an_mp3_file_plays();
    test_web_audio_offline();
    test_granted_sites_and_linked_sheets();
    test_an_attribute_is_a_node();
    test_boxes_placed_by_an_anchor();
    test_empty_boxes_and_shown_summaries();
    test_measures_what_was_parsed_last();
    test_pointer_capture();
    test_listeners_with_a_signal();
    return test::report("test_bindings");
}
