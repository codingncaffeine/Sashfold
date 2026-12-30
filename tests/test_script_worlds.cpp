// Script worlds (bindings::Realm::world): a second realm over a page's own
// document, where an extension's scripts run. Each world has its own
// global, prototypes and wrappers of the nodes; the tree is one. What is
// held here: neither side reaches the other's objects, both see what
// either does to the document, a listener of either hears an event
// dispatched by the other through objects of its own, and what a world
// sets going — observers, timers — runs.

#include "bindings/Realm.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "js/Interpreter.h"
#include "net/Url.h"
#include "Test.h"

#include <memory>
#include <string>
#include <string_view>

using namespace sashfold;

namespace {

struct Page {
    std::unique_ptr<dom::Document> document = std::make_unique<dom::Document>();
    std::unique_ptr<bindings::Realm> realm;
    std::string console; // "page:message|" and "<world>:message|", in the order said
    double clock = 1000;

    bindings::HostHooks hooks_for(std::string who)
    {
        bindings::HostHooks hooks;
        // A world's console is its page's: what a world says is marked by
        // the world itself ("@name words"), and told apart here.
        hooks.console = [this, who](std::string_view, std::string_view message) {
            std::string_view words = message;
            std::string speaker = who;
            if (words.starts_with("@")) {
                std::size_t const space = words.find(' ');
                speaker = std::string(words.substr(1, space == std::string_view::npos ? words.size() - 1 : space - 1));
                words = space == std::string_view::npos ? std::string_view {} : words.substr(space + 1);
            }
            console += speaker + ":" + std::string(words) + "|";
        };
        hooks.now = [this] { return clock; };
        hooks.frame_document = [](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy*,
                                   std::vector<bindings::FrameAncestor> const&, std::optional<net::Url> const& target) -> std::optional<bindings::FrameDocument> {
            if (target) {
                bindings::FrameDocument answer;
                answer.content_type = "text/html";
                answer.url = *target;
                answer.origin = base;
                return answer;
            }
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
        return hooks;
    }

    explicit Page(std::string_view html)
    {
        realm = std::make_unique<bindings::Realm>(*document, *net::parse_url("https://example.test/page.html"), hooks_for("page"));
        // A collection at every allocation: what is not rooted is found.
        realm->interpreter().heap().set_stress(true);
        html::parse_document_bytes_into(*document, html, realm.get());
        realm->document_parsed();
    }

    bindings::Realm& world(std::string const& name)
    {
        if (bindings::Realm* const there = realm->existing_world(name))
            return *there;
        bindings::Realm& made = realm->world(name, [this, name] { return hooks_for(name); });
        made.run("{ const say = console.log.bind(console); console.log = (...words) => say('@" + name + "', ...words); }", "<mark>");
        return made;
    }
    void in_page(std::string_view source) { realm->run(source, "<page>"); }
    void in_world(std::string const& name, std::string_view source) { world(name).run(source, "<" + name + ">"); }
    // The console since it was last taken.
    std::string said()
    {
        std::string out = std::move(console);
        console.clear();
        return out;
    }
    void turn(double ms = 0)
    {
        clock += ms;
        realm->run_pending();
    }
};

void test_globals_and_wrappers_are_apart()
{
    Page page("<!doctype html><title>One</title><body><p id=a>first</p></body>");
    page.in_page("window.shared = 'page'; Node.prototype.contains = function () { return 'tampered'; }; document.body.mark = 'page';");
    // The world's global is its own, its prototypes untouched, and the
    // node's own properties another object's.
    page.in_world("ext", "console.log(typeof window.shared, document.body.contains(document.body), String(document.body.mark))");
    CHECK_EQ(page.said(), std::string("ext:undefined true undefined|"));
    page.in_world("ext", "window.shared = 'ext'; document.body.mark = 'ext'; Element.prototype.remove = null;");
    page.in_page("console.log(window.shared, document.body.mark, typeof document.body.remove)");
    CHECK_EQ(page.said(), std::string("page:page page function|"));
    // A world's wrapper of a node is one object for as long as the world is.
    page.in_world("ext", "console.log(document.body === document.body, document.getElementById('a') === document.querySelector('p'), document.body.mark, "
                         "document.body instanceof HTMLBodyElement, document.defaultView === window, window === self)");
    CHECK_EQ(page.said(), std::string("ext:true true ext true true true|"));
    // A second world is as far from the first as from the page.
    page.in_world("other", "console.log(typeof window.shared, String(document.body.mark), typeof Element.prototype.remove)");
    CHECK_EQ(page.said(), std::string("other:undefined undefined function|"));
    CHECK(page.realm->existing_world("ext") != nullptr);
    CHECK(page.realm->existing_world("nobody") == nullptr);
    CHECK(&page.world("ext") == page.realm->existing_world("ext"));
}

void test_the_tree_is_one()
{
    Page page("<!doctype html><title>One</title><body><p id=a>first</p></body>");
    // What a world does to the document the page sees done, and the other
    // way round.
    page.in_world("ext", "const made = document.createElement('div'); made.id = 'made'; made.textContent = 'from the world'; "
                         "document.body.appendChild(made); document.title = 'Changed';");
    page.in_page("console.log(document.getElementById('made').textContent, document.title, document.body.children.length)");
    CHECK_EQ(page.said(), std::string("page:from the world Changed 2|"));
    page.in_page("document.getElementById('made').setAttribute('data-seen', 'yes'); document.getElementById('a').remove();");
    page.in_world("ext", "console.log(made.dataset.seen, made === document.getElementById('made'), document.getElementById('a'), document.body.children.length)");
    CHECK_EQ(page.said(), std::string("ext:yes true null 1|"));
    // A node the world holds and the page removed is still the world's object.
    page.in_world("ext", "console.log(made.isConnected); ");
    page.in_page("document.getElementById('made').remove()");
    page.in_world("ext", "console.log(made.isConnected, made.textContent)");
    CHECK_EQ(page.said(), std::string("ext:true|ext:false from the world|"));
}

void test_a_frame_goes_whichever_world_takes_it_out()
{
    // The page's frame taken out by a world's script is closed, as it is by
    // the page's own; and a world's frame by the page's.
    Page page("<!doctype html><body><iframe id=theirs></iframe></body>");
    page.in_page("window.inside = document.getElementById('theirs').contentWindow; console.log(inside.closed)");
    page.in_world("ext", "document.getElementById('theirs').remove()");
    page.in_page("console.log(inside.closed)");
    CHECK_EQ(page.said(), std::string("page:false|page:true|"));
    page.in_world("ext", "const made = document.createElement('iframe'); made.id = 'ours'; document.body.appendChild(made); "
                         "window.inside = made.contentWindow; console.log(inside.closed)");
    page.in_page("document.getElementById('ours').remove()");
    page.in_world("ext", "console.log(inside.closed)");
    CHECK_EQ(page.said(), std::string("ext:false|ext:true|"));
}

void test_a_frame_has_a_window_for_each_world()
{
    // A frame's window, and its document, are the asking world's own: what
    // the page put on them is not there, and the tree under them is one.
    Page page("<!doctype html><body><iframe id=f name=inner srcdoc=\"<body><p id=p>words</p></body>\"></iframe></body>");
    page.turn();
    page.in_page("const f = document.getElementById('f'); f.contentWindow.mark = 'page'; f.contentDocument.mark = 'page'; f.contentWindow.Node.prototype.contains = null;");
    page.in_world("ext", "const f = document.getElementById('f'); const w = f.contentWindow; const d = f.contentDocument; "
                         "console.log(w !== null, w === f.contentWindow, w === window[0], w === frames.inner, window.length); "
                         "console.log(String(w.mark), String(d.mark), d === w.document, d.defaultView === w, typeof w.Node.prototype.contains); "
                         "console.log(w.parent === window, w.top === window, w.frameElement === f, d.getElementById('p').textContent)");
    CHECK_EQ(page.said(), std::string("ext:true true true true 1|ext:undefined undefined true true function|ext:true true true words|"));
    // And neither world's reaches the other: what one puts there is its own.
    page.in_world("ext", "w.mine = 1; d.getElementById('p').textContent = 'changed'");
    page.in_page("console.log(String(f.contentWindow.mine), f.contentDocument.getElementById('p').textContent, f.contentWindow.parent === window)");
    CHECK_EQ(page.said(), std::string("page:undefined changed true|"));
    // The window a world holds goes on with the frame to its next document.
    page.in_page("f.srcdoc = '<body><p id=p>second</p></body>'");
    page.turn();
    page.turn();
    page.in_world("ext", "console.log(w === f.contentWindow, w.document.getElementById('p').textContent, String(w.mine), w.closed)");
    CHECK_EQ(page.said(), std::string("ext:true second undefined false|"));
    page.in_page("f.remove()");
    page.in_world("ext", "console.log(w.closed, f.contentWindow, f.contentDocument, window.length)");
    CHECK_EQ(page.said(), std::string("ext:true null null 0|"));
}

void test_a_worlds_frame_is_the_pages()
{
    // A frame a world's script puts in is the document's, as any other: the
    // page finds itself above it and not the world.
    Page page("<!doctype html><body></body>");
    page.in_world("ext", "const made = document.createElement('iframe'); made.id = 'made'; document.body.append(made); made.contentWindow.mark = 'ext'; "
                         "console.log(window.length, made.contentWindow.parent === window)");
    page.in_page("const f = document.getElementById('made'); window.own = 'page'; "
                 "console.log(window.length, f.contentWindow === window[0], f.contentWindow.parent === window, f.contentWindow.parent.own, String(f.contentWindow.mark))");
    CHECK_EQ(page.said(), std::string("ext:1 true|page:1 true true page undefined|"));
}

void test_messages_between_frames_name_each_worlds_window()
{
    Page page("<!doctype html><body><iframe id=f srcdoc=\"<script>addEventListener('message', e => { window.seen = e.source === parent; e.source.postMessage('answer', '*'); })</script>\"></iframe></body>");
    page.turn();
    page.in_page("addEventListener('message', e => console.log(e.data, e.source === document.getElementById('f').contentWindow))");
    page.in_world("ext", "const f = document.getElementById('f'); addEventListener('message', e => console.log(e.data, e.source === f.contentWindow)); "
                         "f.contentWindow.postMessage('asked', '*')");
    page.turn();
    page.turn();
    page.in_page("console.log(document.getElementById('f').contentWindow.seen)");
    CHECK_EQ(page.said(), std::string("page:answer true|ext:answer true|page:true|"));
}

void test_the_address_and_history_are_the_documents()
{
    Page page("<!doctype html><body><iframe id=f srcdoc=\"<body></body>\"></iframe></body>");
    page.turn();
    page.in_page("addEventListener('hashchange', () => console.log('hash', location.hash))");
    page.in_world("ext", "addEventListener('hashchange', () => console.log('hash', location.hash)); location.hash = 'one'");
    page.turn();
    CHECK_EQ(page.said(), std::string("page:hash #one|ext:hash #one|"));
    page.in_page("location.hash = 'two'");
    page.turn();
    CHECK_EQ(page.said(), std::string("page:hash #two|ext:hash #two|"));
    page.in_world("ext", "history.pushState({ a: 1 }, '', '?pushed'); console.log(location.search, history.length, history.state.a, history.state === history.state)");
    page.in_page("console.log(location.search, history.length, history.state.a, history.state instanceof Object)");
    CHECK_EQ(page.said(), std::string("ext:?pushed 2 1 true|page:?pushed 2 1 true|"));
    page.in_page("history.replaceState('words', '')");
    page.in_world("ext", "console.log(history.state)");
    CHECK_EQ(page.said(), std::string("ext:words|"));
    // Only a document of the page's is navigated by a world's script inside
    // it: the frame goes, for the page too.
    page.in_world("ext", "document.getElementById('f').contentWindow.location = 'about:blank?gone'");
    page.turn();
    page.turn();
    page.in_page("console.log(document.getElementById('f').contentWindow.location.href)");
    CHECK_EQ(page.said(), std::string("page:about:blank?gone|"));
}

void test_events_cross_worlds()
{
    Page page("<!doctype html><body><button id=b>go</button></body>");
    page.in_page("document.body.addEventListener('click', e => console.log('click', e.target.id, e instanceof MouseEvent, "
                 "e.target === document.getElementById('b'), e.currentTarget === document.body, typeof e.target.worldly));");
    page.in_world("ext", "document.getElementById('b').worldly = true; "
                         "document.body.addEventListener('click', e => console.log('click', e.target.id, e instanceof MouseEvent, "
                         "e.target === document.getElementById('b'), e.currentTarget === document.body, typeof e.target.worldly, e.eventPhase));");
    // The page's own click: both hear it in the order they were added, each
    // through its own objects.
    page.in_page("document.getElementById('b').click()");
    CHECK_EQ(page.said(), std::string("page:click b true true true undefined|ext:click b true true true boolean 3|"));
    // The world's click: the page hears it too, and still first.
    page.in_world("ext", "document.getElementById('b').click()");
    CHECK_EQ(page.said(), std::string("page:click b true true true undefined|ext:click b true true true boolean 3|"));

    // An event of the world's own making, with something in it: the page is
    // handed a copy of what it carries, made of the page's own objects.
    page.in_page("document.addEventListener('ping', e => console.log('ping', e.detail.n, e instanceof CustomEvent, "
                 "Object.getPrototypeOf(e.detail) === Object.prototype, e.detail === e.detail, e.target.id));");
    page.in_world("ext", "window.carried = { n: 5 }; "
                         "document.addEventListener('ping', e => console.log('ping', e.detail === carried)); "
                         "document.getElementById('b').dispatchEvent(new CustomEvent('ping', { detail: carried, bubbles: true }));");
    CHECK_EQ(page.said(), std::string("page:ping 5 true true true b|ext:ping true|"));

    // One event for both: what either does to it the other finds done.
    page.in_world("ext", "document.addEventListener('ask', e => { e.preventDefault(); });");
    page.in_page("const asked = new Event('ask', { cancelable: true, bubbles: true }); "
                 "console.log(document.body.dispatchEvent(asked), asked.defaultPrevented);");
    CHECK_EQ(page.said(), std::string("page:false true|"));
    page.in_page("document.body.addEventListener('hush', e => { console.log('page hears'); e.stopImmediatePropagation(); });");
    page.in_world("ext", "document.body.addEventListener('hush', () => console.log('never')); "
                         "document.addEventListener('hush', () => console.log('never either'));");
    page.in_page("document.body.dispatchEvent(new Event('hush', { bubbles: true }))");
    CHECK_EQ(page.said(), std::string("page:page hears|"));
    // Capturing listeners of both run before either's bubbling one.
    page.in_page("document.addEventListener('order', () => console.log('capture'), true); document.body.addEventListener('order', () => console.log('bubble'));");
    page.in_world("ext", "document.addEventListener('order', () => console.log('capture'), true); document.body.addEventListener('order', () => console.log('bubble'));");
    page.in_page("document.getElementById('b').dispatchEvent(new Event('order', { bubbles: true }))");
    CHECK_EQ(page.said(), std::string("page:capture|ext:capture|page:bubble|ext:bubble|"));
    // A listener taken off again, and one that runs once.
    page.in_world("ext", "const once = () => console.log('once'); const off = () => console.log('off'); "
                         "document.body.addEventListener('twice', once, { once: true }); document.body.addEventListener('twice', off); "
                         "document.body.removeEventListener('twice', off);");
    page.in_page("document.body.dispatchEvent(new Event('twice')); document.body.dispatchEvent(new Event('twice'));");
    CHECK_EQ(page.said(), std::string("ext:once|"));
    // An on<event> handler of the world's is its own too.
    page.in_world("ext", "document.body.onkeyup = e => console.log('handler', e.type, this === window);");
    page.in_page("console.log(document.body.onkeyup); document.body.dispatchEvent(new Event('keyup'));");
    CHECK_EQ(page.said(), std::string("page:null|ext:handler keyup true|"));
}

void test_the_window_hears_too()
{
    Page page("<!doctype html><body></body>");
    // A message the page posts to its own window reaches the world's
    // listener, with data of the world's own and its own window as the source.
    page.in_world("ext", "window.addEventListener('message', e => console.log('message', e.data.hi, e.source === window, e.origin, "
                         "Object.getPrototypeOf(e.data) === Object.prototype, e instanceof MessageEvent));");
    page.in_page("window.addEventListener('message', e => console.log('message', e.data.hi, e.source === window)); window.postMessage({ hi: 7 }, '*');");
    page.turn();
    CHECK_EQ(page.said(), std::string("ext:message 7 true https://example.test true true|page:message 7 true|"));
    // And the other way: the world posts, the page hears.
    page.in_world("ext", "window.postMessage({ hi: 8 }, '*')");
    page.turn();
    std::string const heard = page.said();
    CHECK(heard.find("page:message 8 ") != std::string::npos);
    CHECK(heard.find("ext:message 8 ") != std::string::npos);
    // An event at the window itself.
    page.in_world("ext", "window.addEventListener('resize', () => console.log('resized'));");
    page.in_page("window.dispatchEvent(new Event('resize'))");
    CHECK_EQ(page.said(), std::string("ext:resized|"));
}

void test_observers_and_timers_run()
{
    Page page("<!doctype html><body><ul id=list></ul></body>");
    // The world watches; the page changes; the world is told, in records
    // and nodes of its own.
    page.in_world("ext", "window.list = document.getElementById('list'); "
                         "new MutationObserver((records, observer) => console.log('saw', records.length, records[0].type, "
                         "records[0].target === list, records[0].addedNodes.length ? records[0].addedNodes[0].textContent : 'none', records instanceof Array, "
                         "records[0] instanceof MutationRecord, observer instanceof MutationObserver))"
                         ".observe(document.body, { childList: true, subtree: true, attributes: true });");
    page.in_page("const item = document.createElement('li'); item.textContent = 'one'; document.getElementById('list').appendChild(item);");
    CHECK_EQ(page.said(), std::string("ext:saw 1 childList true one true true true|"));
    // And a watcher of the page's is told of what the world does, in its own.
    page.in_page("new MutationObserver(records => console.log('saw', records[0].attributeName, records[0].target === document.getElementById('list'), "
                 "records instanceof Array)).observe(document.getElementById('list'), { attributes: true });");
    page.in_world("ext", "list.setAttribute('data-n', '2')");
    std::string const both = page.said();
    CHECK(both.find("page:saw data-n true true|") != std::string::npos);
    CHECK(both.find("ext:saw 1 attributes true none true true true|") != std::string::npos);
    // A timer the world set runs as the world's.
    page.in_world("ext", "setTimeout(() => console.log('later', typeof list, this === undefined || this === window), 20); "
                         "Promise.resolve().then(() => console.log('soon'));");
    CHECK_EQ(page.said(), std::string("ext:soon|"));
    page.turn(10);
    CHECK_EQ(page.said(), std::string(""));
    page.turn(20);
    CHECK_EQ(page.said(), std::string("ext:later object true|"));
}

void test_no_way_across()
{
    Page page("<!doctype html><body><p id=a>x</p></body>");
    page.in_page("window.secret = 'page only'; window.addEventListener('probe', e => { window.caught = e; });");
    // What the world can reach of its own document's window is its own.
    page.in_world("ext", "console.log(window.top === window, window.parent === window, window.frames === window, typeof top.secret, "
                         "typeof document.defaultView.secret, typeof globalThis.secret)");
    CHECK_EQ(page.said(), std::string("ext:true true true undefined undefined undefined|"));
    // An event the world made is not the world's object in the page's hands.
    page.in_world("ext", "window.mine = new Event('probe'); mine.extra = 'world only'; window.dispatchEvent(mine);");
    page.in_page("console.log(caught instanceof Event, typeof caught.extra, caught.type, caught.constructor === Event)");
    CHECK_EQ(page.said(), std::string("page:true undefined probe true|"));
    // The page cannot find the world's functions on anything they share.
    page.in_world("ext", "document.getElementById('a').addEventListener('x', function worldListener() {}); document.getElementById('a').hidden = true;");
    page.in_page("const a = document.getElementById('a'); console.log(a.hidden, Object.keys(a).length, typeof a.onx)");
    CHECK_EQ(page.said(), std::string("page:true 0 undefined|"));
}

void test_what_is_the_documents_is_shared()
{
    Page page("<!doctype html><body><p id=a>x</p></body>");
    // The page's state as a document, read by the world: how far it has
    // loaded, and where it is once a script has moved it.
    page.in_world("ext", "console.log(document.readyState, location.pathname)");
    CHECK_EQ(page.said(), std::string("ext:complete /page.html|"));
    page.in_page("history.pushState({ at: 2 }, '', '/moved?x=1')");
    page.in_world("ext", "console.log(location.pathname, location.search, document.URL)");
    CHECK_EQ(page.said(), std::string("ext:/moved ?x=1 https://example.test/moved?x=1|"));
    page.in_world("ext", "history.replaceState(null, '', '/by-the-world')");
    page.in_page("console.log(location.pathname)");
    page.in_world("ext", "console.log(location.pathname)");
    CHECK_EQ(page.said(), std::string("page:/by-the-world|ext:/by-the-world|"));
}

void test_a_worlds_changes_are_the_pages()
{
    Page page("<!doctype html><body><p id=a>x</p></body>");
    // The host restyles and draws by the page's count of changes: what a
    // world's script changes has to move it, and only then.
    page.world("ext");
    std::uint64_t const before = page.realm->mutation_count();
    std::uint64_t const styles_before = page.realm->style_mutation_count();
    CHECK_EQ(page.realm->mutation_count(), before); // asking changes nothing
    page.in_world("ext", "document.getElementById('a').textContent = 'changed'");
    std::uint64_t const after = page.realm->mutation_count();
    CHECK(after > before);
    CHECK_EQ(page.realm->mutation_count(), after);
    CHECK(page.realm->tree_mutation_count() >= after);
    CHECK(page.realm->style_mutation_count() >= styles_before);
    page.in_page("document.getElementById('a').textContent = 'again'");
    CHECK(page.realm->mutation_count() > after);
    // And the world's own count follows the page's.
    CHECK_EQ(page.world("ext").mutation_count(), page.realm->mutation_count());
}

void test_an_inserted_script_is_the_pages()
{
    Page page("<!doctype html><title>Scripts</title><body><p id=a>first</p></body>");
    // A script element a world puts into the document runs as the page's
    // own: it sees the page's globals and none of the world's, and what it
    // declares is the page's.
    page.in_page("var who = 'the page';");
    page.in_world("ext", "var who = 'the world'; const made = document.createElement('script'); "
                         "made.textContent = 'console.log(who); var left = 1;'; document.documentElement.appendChild(made); "
                         "console.log(typeof left);");
    CHECK_EQ(page.said(), std::string("page:the page|ext:undefined|"));
    page.in_page("console.log(typeof left)");
    CHECK_EQ(page.said(), std::string("page:number|"));
    // Markup a world parses never runs, there or in the page.
    page.in_world("ext", "const box = document.createElement('div'); box.innerHTML = '<script>console.log(1)</' + 'script>'; "
                         "document.body.appendChild(box); console.log('quiet');");
    CHECK_EQ(page.said(), std::string("ext:quiet|"));
}

void test_a_world_ends_with_its_page()
{
    // The page goes while the world holds nodes, listeners, an observer and
    // a timer: nothing of it is touched afterwards.
    auto page = std::make_unique<Page>("<!doctype html><body><p id=a>x</p></body>");
    page->in_world("ext", "window.kept = [document.body, document.getElementById('a')]; document.addEventListener('click', () => {}); "
                          "new MutationObserver(() => {}).observe(document, { subtree: true, childList: true }); setInterval(() => {}, 5);");
    page->in_world("second", "window.kept = document.documentElement; setTimeout(() => {}, 1000);");
    page->turn(6);
    page.reset();
    CHECK(true);
}

void test_listeners_run_in_the_order_they_were_added()
{
    Page page("<!doctype html><body><button id=b>x</button></body>");
    page.in_world("early", "window.addEventListener('click', event => { console.log('first'); if (window.stops) event.stopImmediatePropagation(); }, true)");
    page.in_page("window.addEventListener('click', () => console.log('second'), true); document.getElementById('b').onclick = () => console.log('handler')");
    page.in_world("late", "window.addEventListener('click', () => console.log('third'), true)");
    page.in_page("window.addEventListener('click', () => console.log('fourth'), true)");
    std::string const all = "early:first|page:second|late:third|page:fourth|page:handler|";
    // Whichever world the event is sent from.
    page.in_page("document.getElementById('b').click()");
    CHECK_EQ(page.said(), all);
    page.in_world("late", "document.getElementById('b').click()");
    CHECK_EQ(page.said(), all);
    // The one that was there first can keep the event from all the others.
    page.in_world("early", "window.stops = true");
    page.in_page("document.getElementById('b').click()");
    CHECK_EQ(page.said(), std::string("early:first|"));
}

void test_a_handler_in_the_markup_is_the_pages()
{
    Page page("<!doctype html><body><button id=b onclick='hear(typeof secret)'>x</button><script>function hear(what) { console.log('heard', what); }</script></body>");
    // Run once, in the page's globals, though the page's scripts never
    // reached the button and it is another world that clicks it.
    page.in_world("ext", "window.secret = 1; window.hear = () => console.log('wrong world'); document.getElementById('b').click()");
    CHECK_EQ(page.said(), std::string("page:heard undefined|"));
    page.in_world("ext", "console.log(document.getElementById('b').onclick)");
    CHECK_EQ(page.said(), std::string("ext:null|"));
    page.in_world("ext", "document.body.innerHTML = '<i onclick=\"hear(1)\"></i>'; document.querySelector('i').click()");
    CHECK_EQ(page.said(), std::string("page:heard 1|"));
}

void test_what_a_world_writes_is_the_pages()
{
    Page page("<!doctype html><body><iframe id=f></iframe></body>");
    page.in_page("var whose = 'page'");
    page.in_world("ext", "var whose = 'ext'; const d = document.getElementById('f').contentDocument; d.open(); "
                         "d.write('<p>written</p><script>console.log(parent.whose)</' + 'script>'); d.close(); console.log(d.body.textContent.slice(0, 7))");
    CHECK_EQ(page.said(), std::string("page:page|ext:written|"));
}

}

int main()
{
    test_globals_and_wrappers_are_apart();
    test_the_tree_is_one();
    test_a_frame_goes_whichever_world_takes_it_out();
    test_a_frame_has_a_window_for_each_world();
    test_a_worlds_frame_is_the_pages();
    test_messages_between_frames_name_each_worlds_window();
    test_the_address_and_history_are_the_documents();
    test_events_cross_worlds();
    test_the_window_hears_too();
    test_observers_and_timers_run();
    test_no_way_across();
    test_what_is_the_documents_is_shared();
    test_a_worlds_changes_are_the_pages();
    test_an_inserted_script_is_the_pages();
    test_a_world_ends_with_its_page();
    test_listeners_run_in_the_order_they_were_added();
    test_a_handler_in_the_markup_is_the_pages();
    test_what_a_world_writes_is_the_pages();
    return test::report("test_script_worlds");
}
