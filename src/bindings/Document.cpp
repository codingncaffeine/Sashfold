#include "bindings/NodeSupport.h"

// The Document interface (DOM §4.5, HTML §3.1), DOMParser, and the
// DOMImplementation behind document.implementation.

#include "core/Ascii.h"
#include "core/Unicode.h"
#include "css/StyleResolver.h"
#include "html/Serializer.h"
#include "html/TreeBuilder.h"
#include "js/Runtime.h"
#include "net/Filters.h"
#include "text/FontManager.h"
#include "xml/Parser.h"

#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::bindings {

namespace {

// A ViewTransition (css-view-transitions-1 §9), what startViewTransition
// hands back. Nothing here draws a transition yet, so every one is skipped
// the way the standard has a user agent skip one it cannot show, in the
// task that would have set it up (InvalidStateError): the update callback
// then runs in a task of its own and updateCallbackDone follows it; ready
// is rejected, the rejection handled; finished follows updateCallbackDone.
// The page's changes land, and its code runs in the order it would in a
// browser; only the animation between the two states is not shown.
class ViewTransitionObject final : public js::Object {
public:
    enum class Phase : std::uint8_t { PendingCapture, UpdateCallbackCalled, Done };
    ViewTransitionObject(js::Object* prototype, js::RealmRecord* realm, js::Value const& the_callback,
        js::PromiseCapability const& the_update_done, js::PromiseCapability const& the_ready, js::PromiseCapability const& the_finished)
        : Object(prototype, Class::Host)
        , callback(the_callback)
        , update_done(the_update_done)
        , ready(the_ready)
        , finished(the_finished)
        , m_realm(realm)
    {
    }
    js::Value callback; // undefined for none
    js::PromiseCapability update_done;
    js::PromiseCapability ready;
    js::PromiseCapability finished;
    Phase phase = Phase::PendingCapture;
    js::RealmRecord* home_realm() const override { return m_realm; }
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(callback);
        for (js::PromiseCapability const* capability : { &update_done, &ready, &finished }) {
            tracer.visit(capability->promise);
            tracer.visit(capability->resolve);
            tracer.visit(capability->reject);
        }
    }

private:
    js::RealmRecord* m_realm;
};

std::optional<ViewTransitionObject*> this_transition(js::Interpreter& interp, js::Value const& this_value)
{
    auto* found = this_value.is_object() ? dynamic_cast<ViewTransitionObject*>(this_value.as_object()) : nullptr;
    if (found == nullptr) {
        interp.throw_type_error("Illegal invocation");
        return std::nullopt;
    }
    return found;
}

// "Call the update callback" (§9.1.3): what the callback returns, a promise
// or not, settles updateCallbackDone; a throw rejects it.
void call_update_callback(Realm::Internals& in, ViewTransitionObject& transition)
{
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    interp.root(js::Value::object(&transition));
    if (transition.phase != ViewTransitionObject::Phase::Done)
        transition.phase = ViewTransitionObject::Phase::UpdateCallbackCalled;
    js::Value result = js::Value::undefined();
    if (js::Interpreter::is_callable(transition.callback)) {
        std::optional<js::Value> const returned = interp.call(transition.callback, js::Value::undefined(), {});
        if (!returned) {
            js::Value const thrown[] = { interp.take_exception() };
            interp.root(thrown[0]);
            static_cast<void>(interp.call(transition.update_done.reject, js::Value::undefined(), thrown));
            return;
        }
        result = *returned;
    }
    interp.root(result);
    // updateCallbackDone is a Promise<undefined>: it follows the callback's
    // promise, fulfilled with undefined, rejected with its reason.
    js::Value const promise_constructor = js::Value::object(interp.intrinsics().promise_constructor);
    std::optional<js::Value> const callback_promise = js::promise_resolve(interp, promise_constructor, result);
    if (!callback_promise)
        return;
    interp.root(*callback_promise);
    std::optional<js::Value> const then = interp.get(*callback_promise, "then");
    if (!then || !js::Interpreter::is_callable(*then))
        return;
    interp.root(*then);
    js::ClosureFunction* to_undefined = interp.new_closure("", 1, {},
        [](js::Interpreter&, js::ClosureFunction&, js::Value const&, Args) -> Native { return js::Value::undefined(); });
    js::Value const reactions[] = { js::Value::object(to_undefined) };
    std::optional<js::Value> const chained = interp.call(*then, *callback_promise, reactions);
    if (!chained)
        return;
    interp.root(*chained);
    js::Value const results[] = { *chained };
    static_cast<void>(interp.call(transition.update_done.resolve, js::Value::undefined(), results));
}

// "Skip the view transition" (§9.1.5) with `reason`.
void skip_view_transition(Realm::Internals& in, ViewTransitionObject& transition, js::Value const& reason)
{
    js::Interpreter& interp = in.interpreter;
    if (transition.phase == ViewTransitionObject::Phase::Done)
        return;
    js::Interpreter::Roots const roots(interp);
    interp.root(js::Value::object(&transition));
    interp.root(reason);
    if (transition.phase == ViewTransitionObject::Phase::PendingCapture) {
        auto held = std::make_shared<js::Persistent>(interp.heap(), js::Value::object(&transition));
        in.post_task([&in, held] {
            Realm::Internals::Entry const entry(in);
            call_update_callback(in, *static_cast<ViewTransitionObject*>(held->value().as_object()));
        });
    }
    if (in.active_view_transition == &transition)
        in.active_view_transition = nullptr;
    transition.phase = ViewTransitionObject::Phase::Done;
    // ready is rejected, the rejection marked handled: a page is not told
    // of a rejection the standard makes on its behalf.
    if (auto* ready = dynamic_cast<js::PromiseObject*>(transition.ready.promise.as_object()))
        ready->set_handled();
    js::Value const reasons[] = { reason };
    static_cast<void>(interp.call(transition.ready.reject, js::Value::undefined(), reasons));
    // finished follows updateCallbackDone.
    js::Value const done[] = { transition.update_done.promise };
    static_cast<void>(interp.call(transition.finished.resolve, js::Value::undefined(), done));
}

Native start_view_transition(Realm::Internals& internals, Args args)
{
    js::Interpreter& interp = internals.interpreter;
    js::Interpreter::Roots const roots(interp);
    js::Value callback = js::argument(args, 0);
    interp.root(callback);
    // Level 2's StartViewTransitionOptions: { update, types }.
    if (callback.is_object() && !js::Interpreter::is_callable(callback)) {
        std::optional<js::Value> const update = interp.get(callback, "update");
        if (!update)
            return std::nullopt;
        callback = update->is_nullish() ? js::Value::undefined() : *update;
        interp.root(callback);
    }
    if (!callback.is_nullish() && !js::Interpreter::is_callable(callback))
        return interp.throw_type_error("Failed to execute 'startViewTransition' on 'Document': The provided value is not of type '(UpdateCallback or StartViewTransitionOptions)'.");
    if (callback.is_null())
        callback = js::Value::undefined();
    js::Value const promise_constructor = js::Value::object(interp.intrinsics().promise_constructor);
    js::PromiseCapability capabilities[3];
    for (js::PromiseCapability& capability : capabilities) {
        std::optional<js::PromiseCapability> const made = js::new_promise_capability(interp, promise_constructor);
        if (!made)
            return std::nullopt;
        capability = *made;
        interp.root(capability.promise);
        interp.root(capability.resolve);
        interp.root(capability.reject);
    }
    ViewTransitionObject* transition = interp.heap().allocate<ViewTransitionObject>(
        internals.prototype("ViewTransition"), internals.realm_record, callback, capabilities[0], capabilities[1], capabilities[2]);
    interp.root(js::Value::object(transition));
    if (internals.active_view_transition != nullptr) {
        skip_view_transition(internals, *static_cast<ViewTransitionObject*>(internals.active_view_transition),
            dom_exception_value(internals, "AbortError", "Transition was skipped because another transition started."));
    }
    internals.active_view_transition = transition;
    // "Perform pending transition operations" at the next rendering
    // opportunity (§9.1.1): nothing here captures a state, so the
    // transition is skipped there.
    auto held = std::make_shared<js::Persistent>(interp.heap(), js::Value::object(transition));
    internals.post_task([&internals, held] {
        Realm::Internals::Entry const entry(internals);
        auto& pending = *static_cast<ViewTransitionObject*>(held->value().as_object());
        if (pending.phase != ViewTransitionObject::Phase::PendingCapture)
            return;
        skip_view_transition(internals, pending,
            dom_exception_value(internals, "InvalidStateError", "Transition was skipped because this engine does not show one yet."));
    });
    return js::Value::object(transition);
}

// The element at a viewport point for elementFromPoint (CSSOM View §5.1):
// x and y are doubles (a TypeError for one not finite); a point outside the
// viewport is no element, and so is one where the host has nothing to say.
// Nullopt with an exception pending.
std::optional<dom::Element const*> element_at_point(Realm::Internals& in, Args args)
{
    double point[2] = {};
    for (std::size_t i = 0; i < 2; ++i) {
        std::optional<double> const number = in.interpreter.to_number(js::argument(args, i));
        if (!number)
            return std::nullopt;
        if (!std::isfinite(*number)) {
            in.interpreter.throw_type_error("The provided double value is non-finite.");
            return std::nullopt;
        }
        point[i] = *number;
    }
    if (in.hooks.refresh_viewport)
        in.hooks.refresh_viewport();
    if (point[0] < 0 || point[1] < 0 || point[0] > static_cast<double>(in.hooks.viewport_width) || point[1] > static_cast<double>(in.hooks.viewport_height))
        return static_cast<dom::Element const*>(nullptr);
    if (!in.hooks.element_from_point)
        return static_cast<dom::Element const*>(nullptr);
    return in.hooks.element_from_point(static_cast<float>(point[0]), static_cast<float>(point[1]));
}

// Whether `root` is `scope` or above it in the shadow-including tree.
bool shadow_including_inclusive_ancestor(dom::Node const& root, dom::Node const& scope)
{
    for (dom::Node const* node = &scope; node; node = node->parent_or_host()) {
        if (node == &root)
            return true;
    }
    return false;
}

// DOM §4.8 "retarget": the element, or the host of the shadow tree it is in
// (over and over) until that tree is one `scope` is in.
dom::Element const* retargeted(dom::Element const* element, dom::Node const& scope)
{
    while (element) {
        dom::Node const& root = element->root();
        if (!root.is_shadow_root() || shadow_including_inclusive_ancestor(root, scope))
            return element;
        element = &static_cast<dom::ShadowRoot const&>(root).host();
    }
    return nullptr;
}

void install_view_transition(Realm::Internals& in)
{
    js::Object* view_transition = define_interface(in, "ViewTransition", nullptr);
    define_promise_getter(in, *view_transition, "updateCallbackDone", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<ViewTransitionObject*> const found = this_transition(interp, this_value);
        return found ? Native((*found)->update_done.promise) : std::nullopt;
    });
    define_promise_getter(in, *view_transition, "ready", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<ViewTransitionObject*> const found = this_transition(interp, this_value);
        return found ? Native((*found)->ready.promise) : std::nullopt;
    });
    define_promise_getter(in, *view_transition, "finished", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<ViewTransitionObject*> const found = this_transition(interp, this_value);
        return found ? Native((*found)->finished.promise) : std::nullopt;
    });
    define_operation(in.interpreter, *view_transition, "skipTransition", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<ViewTransitionObject*> const found = this_transition(interp, this_value);
        if (!found)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        skip_view_transition(internals, **found, dom_exception_value(internals, "AbortError", "Transition was skipped by skipTransition()."));
        return js::Value::undefined();
    });
}

// Whether a document's cookies are its own to use: the page's are, and a
// frame's of the page's site; to every other frame — a third party — the
// jar is closed, which is what the loader does with its requests.
bool has_storage_access(Realm::Internals const& in)
{
    Realm::Internals const* page = &in;
    while (page->parent_realm != nullptr)
        page = page->parent_realm;
    return page == &in || in.origin_url.host == page->origin_url.host
        || net::registrable_domain(in.origin_url.host) == net::registrable_domain(page->origin_url.host);
}

bool is_valid_element_name(std::string_view name)
{
    if (name.empty())
        return false;
    char const first = name[0];
    if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_' || first == ':'
            || static_cast<unsigned char>(first) >= 0x80))
        return false;
    for (char const c : name) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == '/' || c == '>' || c == '<' || c == '='
            || c == '"' || c == '\'' || c == '\0')
            return false;
    }
    return true;
}

// XML 1.0's Name production (§2.3), which a processing instruction's target
// must match.
bool is_xml_name_character(char32_t c, bool first)
{
    if (c == ':' || (c >= 'A' && c <= 'Z') || c == '_' || (c >= 'a' && c <= 'z') || (c >= 0xC0 && c <= 0xD6) || (c >= 0xD8 && c <= 0xF6)
        || (c >= 0xF8 && c <= 0x2FF) || (c >= 0x370 && c <= 0x37D) || (c >= 0x37F && c <= 0x1FFF) || (c >= 0x200C && c <= 0x200D)
        || (c >= 0x2070 && c <= 0x218F) || (c >= 0x2C00 && c <= 0x2FEF) || (c >= 0x3001 && c <= 0xD7FF) || (c >= 0xF900 && c <= 0xFDCF)
        || (c >= 0xFDF0 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0xEFFFF))
        return true;
    return !first
        && (c == '-' || c == '.' || (c >= '0' && c <= '9') || c == 0xB7 || (c >= 0x300 && c <= 0x36F) || (c >= 0x203F && c <= 0x2040));
}

bool is_xml_name(std::string_view name)
{
    std::u32string const characters = decode_utf8(name);
    if (characters.empty())
        return false;
    for (std::size_t i = 0; i < characters.size(); ++i) {
        if (!is_xml_name_character(characters[i], i == 0))
            return false;
    }
    return true;
}

std::string document_title_text(dom::Document& document)
{
    std::vector<dom::Node*> descendants;
    collect_descendants(document, descendants);
    for (dom::Node* node : descendants) {
        if (node->is_element() && static_cast<dom::Element*>(node)->is_html("title")) {
            std::string const text = html::text_content(*node);
            std::string out;
            bool pending = false;
            for (char const c : text) {
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
                    pending = !out.empty();
                    continue;
                }
                if (pending)
                    out += ' ';
                pending = false;
                out += c;
            }
            return out;
        }
    }
    return "";
}

// The document's live collection of the elements a predicate picks, in tree
// order: the same object each time, kept under `key`. `attributes` when the
// predicate reads them.
template<typename Predicate>
Native collection_of(Realm::Internals& in, dom::Node& root, std::string_view key, bool attributes, Predicate predicate)
{
    return same_live_collection(
        in, root, key, "HTMLCollection",
        [predicate](Realm::Internals&, dom::Node& from, std::vector<dom::Node*>& out) {
            std::vector<dom::Node*> descendants;
            collect_descendants(from, descendants);
            for (dom::Node* node : descendants) {
                if (node->is_element() && predicate(static_cast<dom::Element&>(*node)))
                    out.push_back(node);
            }
        },
        attributes, Naming::Elements);
}

}

// A document a script asked for, owned by the realm.
dom::Document& new_extra_document(Realm::Internals& in)
{
    in.extra_documents.push_back(std::make_unique<dom::Document>());
    // Parsed from a string a script handed over: a template stays a template.
    in.extra_documents.back()->allow_declarative_shadow_roots = false;
    return *in.extra_documents.back();
}

namespace {

// Whose cookies a document has: its own URL's, or its origin's for one with
// no such URL (about:blank, srcdoc, blob:); and the page it is in, for one in
// a frame. Nothing for a document of no server.
struct CookieAsker {
    net::Url const* url = nullptr;
    net::Url const* first_party = nullptr;
};

CookieAsker cookie_asker(Realm::Internals& asked)
{
    Realm::Internals& in = asked.main_world();
    auto const of_a_server = [](net::Url const& url) { return url.scheme != "about" && url.scheme != "blob" && url.scheme != "data"; };
    Realm::Internals* top = &in;
    while (top->parent_realm != nullptr)
        top = top->parent_realm;
    net::Url const& own = of_a_server(in.url) ? in.url : in.origin_url;
    return { of_a_server(own) ? &own : nullptr, top == &in ? nullptr : &top->url };
}

// document.cookie through the hooks, else the realm's own jar.
std::string cookie_string(Realm::Internals& in)
{
    if (in.hooks.cookie_get) {
        CookieAsker const asker = cookie_asker(in);
        return asker.url != nullptr ? in.hooks.cookie_get(*asker.url, asker.first_party) : std::string();
    }
    std::string out;
    for (auto const& [name, value] : in.cookies) {
        if (!out.empty())
            out += "; ";
        out += name + "=" + value;
    }
    return out;
}

void set_cookie(Realm::Internals& in, std::string_view text)
{
    if (in.hooks.cookie_set) {
        if (CookieAsker const asker = cookie_asker(in); asker.url != nullptr)
            in.hooks.cookie_set(*asker.url, asker.first_party, text);
        return;
    }
    // name=value; attributes — the pair kept, a Max-Age of zero or an
    // expiry in the past removing it.
    std::size_t const semicolon = text.find(';');
    std::string_view const pair = text.substr(0, semicolon);
    std::size_t const equals = pair.find('=');
    std::string name(equals == std::string_view::npos ? "" : pair.substr(0, equals));
    std::string value(equals == std::string_view::npos ? pair : pair.substr(equals + 1));
    auto const trim = [](std::string& s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
            s.erase(s.begin());
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
            s.pop_back();
    };
    trim(name);
    trim(value);
    if (name.empty() && value.empty())
        return;
    bool expired = false;
    std::string const rest = ascii_lower(semicolon == std::string_view::npos ? "" : std::string(text.substr(semicolon + 1)));
    if (rest.find("max-age=0") != std::string::npos || rest.find("max-age=-") != std::string::npos
        || rest.find("expires=thu, 01 jan 1970") != std::string::npos)
        expired = true;
    for (auto it = in.cookies.begin(); it != in.cookies.end(); ++it) {
        if (it->first == name) {
            if (expired)
                in.cookies.erase(it);
            else
                it->second = value;
            return;
        }
    }
    if (!expired)
        in.cookies.emplace_back(std::move(name), std::move(value));
}

} // namespace

// elementFromPoint and elementsFromPoint (CSSOM View §5) of a document or a
// shadow root: what the host finds uppermost at a viewport point, retargeted
// against the tree asked (an element in a shadow tree inside it answers as
// that tree's host), null outside the viewport; the list is that element
// and the ones it is drawn inside, the topmost first, each retargeted, once.
Native from_point(Realm::Internals& in, dom::Node& scope, Args args, bool all)
{
    std::optional<dom::Element const*> const hit = element_at_point(in, args);
    if (!hit)
        return std::nullopt;
    dom::Element const* const first = retargeted(*hit, scope);
    if (!all)
        return first ? js::Value::object(in.wrap(const_cast<dom::Element&>(*first))) : js::Value::null();
    js::Interpreter::Roots const roots(in.interpreter);
    js::ArrayObject* const list = in.interpreter.new_array();
    in.interpreter.root(js::Value::object(list));
    dom::Element const* last = nullptr;
    for (dom::Node const* node = *hit; node; node = node->parent_or_host()) {
        if (!node->is_element())
            continue;
        dom::Element const* const element = retargeted(static_cast<dom::Element const*>(node), scope);
        if (element == nullptr || element == last)
            continue;
        last = element;
        list->push(js::Value::object(in.wrap(const_cast<dom::Element&>(*element))));
    }
    return js::Value::object(list);
}

namespace {

// A CaretPosition (CSSOM View §5.4): a place in the document, and the box a
// caret there has.
class CaretPositionObject final : public js::Object {
public:
    CaretPositionObject(js::Object* prototype, js::Value the_node, dom::Node& the_place, std::uint32_t the_offset)
        : Object(prototype, Class::Host)
        , node(the_node)
        , place(&the_place)
        , offset(the_offset)
    {
    }
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(node);
    }
    js::Value node; // keeps the place alive
    dom::Node* place;
    std::uint32_t offset;
};

std::uint32_t index_among_siblings(dom::Node const& node)
{
    std::uint32_t index = 0;
    if (node.parent()) {
        for (dom::Node const* child : node.parent()->children()) {
            if (child == &node)
                break;
            ++index;
        }
    }
    return index;
}

// caretPositionFromPoint and caretRangeFromPoint (CSSOM View §5): the place
// a caret put at a viewport point goes, in text where text is found, else
// at the start of the element there. A place in a shadow tree the caller
// was not given is the one just before its host.
Native caret_from_point(Realm::Internals& in, dom::Document& document, Args args, bool as_range)
{
    js::Interpreter& interp = in.interpreter;
    std::vector<js::Value> point { js::argument(args, 0), js::argument(args, 1) };
    if (as_range) {
        for (js::Value& value : point) {
            if (value.is_undefined())
                value = js::Value::number(0);
        }
    }
    std::vector<dom::Node const*> open;
    js::Value const options = js::argument(args, 2);
    if (!as_range && !options.is_nullish()) {
        if (!options.is_object())
            return interp.throw_type_error("Failed to execute 'caretPositionFromPoint' on 'Document': The provided value is not of type 'CaretPositionFromPointOptions'.");
        std::optional<js::Value> const roots = interp.get(*options.as_object(), interp.key("shadowRoots"));
        if (!roots)
            return std::nullopt;
        if (!roots->is_undefined()) {
            interp.root(*roots);
            std::optional<std::vector<js::Value>> const list = interp.iterable_to_list(*roots);
            if (!list)
                return std::nullopt;
            for (js::Value const& one : *list) {
                dom::Node* const root = in.realm.node_of(one);
                if (!root || !root->is_shadow_root())
                    return interp.throw_type_error("Failed to execute 'caretPositionFromPoint' on 'Document': Failed to convert value to 'ShadowRoot'.");
                open.push_back(root);
            }
        }
    }
    std::optional<dom::Element const*> const hit = element_at_point(in, point);
    if (!hit)
        return std::nullopt;
    if (!*hit || &document != in.document)
        return js::Value::null();
    dom::Node* node = const_cast<dom::Element*>(*hit);
    std::uint32_t offset = 0;
    dom::Element const& element = **hit;
    bool const holds_no_text = element.is_html("input") || element.is_html("textarea") || element.is_html("select") || element.is_html("canvas")
        || element.is_html("img") || element.is_html("video") || element.is_html("audio") || element.namespace_uri() == dom::ns::svg;
    if (!holds_no_text && in.hooks.caret_from_point) {
        std::optional<double> const x = interp.to_number(point[0]);
        std::optional<double> const y = interp.to_number(point[1]);
        if (x && y) {
            if (std::optional<std::pair<dom::Node*, std::uint32_t>> const found = in.hooks.caret_from_point(static_cast<float>(*x), static_cast<float>(*y)))
                std::tie(node, offset) = *found;
        }
    }
    while (true) {
        dom::Node const& root = node->root();
        if (!root.is_shadow_root() || std::ranges::find(open, &root) != open.end())
            break;
        dom::Element& host = static_cast<dom::ShadowRoot const&>(root).host();
        if (!host.parent())
            return js::Value::null();
        offset = index_among_siblings(host);
        node = host.parent();
    }
    if (as_range)
        return collapsed_range(in, *node, offset);
    return js::Value::object(interp.heap().allocate<CaretPositionObject>(in.prototype("CaretPosition"), js::Value::object(in.wrap(*node)), *node, offset));
}

void install_caret_position(Realm::Internals& in)
{
    js::Object* const position = define_interface(in, "CaretPosition", nullptr);
    auto const this_position = [](js::Interpreter& interp, js::Value const& value) -> CaretPositionObject* {
        auto* const found = value.is_object() ? dynamic_cast<CaretPositionObject*>(value.as_object()) : nullptr;
        if (!found)
            interp.throw_type_error("Illegal invocation");
        return found;
    };
    define_getter(in, *position, "offsetNode", [this_position](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        CaretPositionObject const* const self = this_position(interp, this_value);
        return self ? Native(self->node) : std::nullopt;
    });
    define_getter(in, *position, "offset", [this_position](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        CaretPositionObject const* const self = this_position(interp, this_value);
        return self ? Native(js::Value::number(self->offset)) : std::nullopt;
    });
    define_operation(in.interpreter, *position, "getClientRect", 0, [this_position](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        CaretPositionObject const* const self = this_position(interp, this_value);
        return self ? Native(caret_box(internals_of(interp), *self->place, self->offset)) : std::nullopt;
    });
}

} // namespace

// A script-created parser (HTML §8.4.1): the tokenizer over what has been
// written so far, open until document.close(), and the tree builder it feeds.
struct ScriptedParser {
    html::Tokenizer tokenizer;
    html::TreeBuilder builder;
    bool running = false; // the builder is running: a write from a script it runs is the parser's own
    ScriptedParser(dom::Document& document, html::ScriptRunner* runner)
        : tokenizer(html::InputStream(std::u32string()), html::Tokenizer::State::Data)
        , builder(document)
    {
        builder.set_script_runner(runner);
        tokenizer.input().set_open(true);
    }
};

namespace {

// The document open steps (HTML §8.4.1) for the window's own document: what
// it had queued is cancelled, its tree is emptied, and a parser is made that
// waits for document.write.
void open_scripted_parser(Realm::Internals& in)
{
    dom::Document& d = *in.document;
    ++in.document_aborts;
    in.scripted_parser.reset();
    // The documents of its frames are left as it is emptied.
    for (std::size_t i = 0; i < in.child_frames.size(); ++i) {
        if (in.child_frames[i].realm)
            in.child_frames[i].realm->internals().unload_document();
    }
    // The listeners and handlers of the document's nodes and of its window
    // are erased: the nodes go, and a load handler that wrote the document
    // is not there to be run by the load that follows the writing.
    NodeWrapper& own = wrapper_for(in, d);
    own.listeners.clear();
    own.handlers.clear();
    in.window_listeners.clear();
    in.window_handlers.clear();
    while (dom::Node* const child = d.last_child())
        child->remove();
    d.quirks_mode = dom::QuirksMode::No;
    in.deferred_scripts.clear();
    in.scripted_parser = std::make_shared<ScriptedParser>(d, &in.realm);
    if (in.ready_state != "loading") {
        in.ready_state = "loading";
        in.realm.dispatch_event(in.document, "readystatechange");
    }
}

// Parses what has been written. At the end of the file — close() was called
// — the parser is done with and the document finishes in a task of its own:
// the deferred scripts, DOMContentLoaded, the window's load, and then the
// load of the frame element that holds the document.
void run_scripted_parser(Realm::Internals& in)
{
    std::shared_ptr<ScriptedParser> const parser = in.scripted_parser;
    if (!parser || parser->running)
        return;
    parser->running = true;
    parser->builder.run(parser->tokenizer);
    parser->running = false;
    if (!parser->builder.done() || in.scripted_parser != parser)
        return;
    in.scripted_parser.reset();
    in.post_task([&in] {
        if (in.ended || in.scripted_parser)
            return;
        in.realm.document_parsed();
        Realm::Internals* const parent = in.holder;
        if (parent == nullptr || in.ended)
            return;
        for (ChildFrame& frame : parent->child_frames) {
            if (frame.realm.get() == &in.realm && frame.container && frame.container->is_connected()) {
                parent->fire_frame_load(*frame.container);
                break;
            }
        }
    });
}

} // namespace

void replace_document_text(Realm::Internals& in, std::string_view text)
{
    if (in.document->xml || in.active_parser || in.parser_aborted)
        return;
    Realm::Internals::Entry const entry(in);
    top_layer_removed(*in.document);
    open_scripted_parser(in);
    if (std::shared_ptr<ScriptedParser> const parser = in.scripted_parser) {
        parser->tokenizer.input().append(decode_utf8(text));
        parser->tokenizer.input().set_open(false);
        run_scripted_parser(in);
    }
}

void install_document(Realm::Internals& in, js::Object& node_prototype)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    js::Object* document = define_interface(in, "Document", &node_prototype,
        [](js::Interpreter& interp, Args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            dom::Document& made = new_extra_document(internals);
            made.xml = true;
            made.plain = true;
            made.content_type = "application/xml";
            return js::Value::object(internals.wrap(made));
        });
    // An HTML document is an HTMLDocument and an XML one an XMLDocument (DOM
    // §4.5.1): interfaces of their own with nothing of their own, so that a
    // page sees the chain a browser gives it; neither can be constructed.
    define_interface(in, "HTMLDocument", document);
    define_interface(in, "XMLDocument", document);
    install_document_aria_notify(in, *document);

    // ParentNode over the document, and the on<type> handlers: HTML's
    // GlobalEventHandlers, then the document's own (HTML §8.1.8.2, the
    // Fullscreen, Pointer Lock, Page Lifecycle and Prerendering sets).
    define_event_handlers(in, *document, global_event_handler_types());
    static constexpr std::string_view document_event_types[] = { "beforecopy", "beforecut", "beforepaste", "freeze",
        "fullscreenchange", "fullscreenerror", "pointerlockchange", "pointerlockerror", "prerenderingchange", "readystatechange",
        "resume", "visibilitychange", "webkitfullscreenchange", "webkitfullscreenerror" };
    define_event_handlers(in, *document, document_event_types);
    // Everything ParentNode gives an element, the document has too: its own
    // members, which answer for documents.
    install_parent_node(in, *document, true);

    document_getter(in, *document, "documentElement", [](Realm::Internals& internals, dom::Document& d) -> Native { return internals.realm.wrap_or_null(document_element(d)); });
    // rootElement (SVG 2 §5.1.5): the document element when it is an <svg>.
    document_getter(in, *document, "rootElement", [](Realm::Internals& internals, dom::Document& d) -> Native {
        dom::Element* const root = document_element(d);
        return internals.realm.wrap_or_null(root && root->is_svg("svg") ? root : nullptr);
    });
    document_getter(in, *document, "head", [](Realm::Internals& internals, dom::Document& d) -> Native { return internals.realm.wrap_or_null(head_element(d)); });
    define_getter(
        in, *document, "body",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<dom::Document*> const d = this_document(interp, this_value);
            if (!d)
                return std::nullopt;
            return internals_of(interp).realm.wrap_or_null(body_element(**d));
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<dom::Document*> const d = this_document(interp, this_value);
            if (!d)
                return std::nullopt;
            Realm::Internals& internals = internals_of(interp);
            dom::Node* replacement = internals.realm.node_of(js::argument(args, 0));
            if (!replacement || !replacement->is_element()
                || !(static_cast<dom::Element*>(replacement)->is_html("body") || static_cast<dom::Element*>(replacement)->is_html("frameset")))
                return internals.throw_dom_exception("HierarchyRequestError", "The new body element is of type '"
                    + (replacement && replacement->is_element() ? tag_name_of(*static_cast<dom::Element*>(replacement)) : std::string("?")) + "'. It must be either a 'BODY' or 'FRAMESET' element.");
            dom::Element* html = document_element(**d);
            if (!html)
                return internals.throw_dom_exception("HierarchyRequestError", "No document element");
            if (dom::Element* old = body_element(**d)) {
                dom::Node* reference = next_sibling_of(*old);
                remove_node(internals, *old);
                return pre_insert(internals, *html, *replacement, reference) ? js::Value::undefined() : Native(std::nullopt);
            }
            return pre_insert(internals, *html, *replacement, nullptr) ? js::Value::undefined() : Native(std::nullopt);
        });
    define_getter(
        in, *document, "title",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<dom::Document*> const d = this_document(interp, this_value);
            if (!d)
                return std::nullopt;
            return internals_of(interp).string(document_title_text(**d));
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<dom::Document*> const d = this_document(interp, this_value);
            if (!d)
                return std::nullopt;
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            std::vector<dom::Node*> descendants;
            collect_descendants(**d, descendants);
            dom::Element* title = nullptr;
            for (dom::Node* n : descendants) {
                if (n->is_element() && static_cast<dom::Element*>(n)->is_html("title")) {
                    title = static_cast<dom::Element*>(n);
                    break;
                }
            }
            if (!title) {
                dom::Element* head = head_element(**d);
                if (!head)
                    return js::Value::undefined();
                title = (*d)->create<dom::Element>(std::string(dom::ns::html), "title");
                head->append_child(*title);
            }
            replace_children_with_text(internals, *title, *text);
            return js::Value::undefined();
        });
    document_getter(in, *document, "URL", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return internals.string(&d == internals.document ? internals.url.serialize() : d.url.empty() ? "about:blank" : d.url);
    });
    document_getter(in, *document, "documentURI", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return internals.string(&d == internals.document ? internals.url.serialize() : d.url.empty() ? "about:blank" : d.url);
    });
    // [PutForwards=href]: what is assigned to it is where the document goes.
    document_accessor(
        in, *document, "location",
        [](Realm::Internals& internals, dom::Document& d) -> Native {
            if (&d != internals.document || !internals.location)
                return js::Value::null();
            return js::Value::object(internals.location);
        },
        [](Realm::Internals& internals, dom::Document& d, js::Value const& value) -> Native {
            if (&d != internals.document || !internals.location)
                return internals.interpreter.throw_type_error("Failed to set 'location' on 'Document': the document is not shown in a window.");
            if (!internals.interpreter.set(js::Value::object(internals.location), internals.interpreter.key("href"), value, false))
                return std::nullopt;
            return js::Value::undefined();
        });
    // (Kept for each document's own property: Internals::wrap.)
    if (std::optional<js::PropertyDescriptor> const location = document->get_own_property(interpreter.key("location")); location && location->get && location->set) {
        in.same_objects["get document.location"] = *location->get;
        in.same_objects["set document.location"] = *location->set;
        document->delete_property(interpreter.key("location"));
    }
    document_getter(in, *document, "defaultView", [](Realm::Internals& internals, dom::Document& d) -> Native {
        if (&d != internals.document)
            return js::Value::null();
        return js::Value::object(internals.window_proxy());
    });
    document_getter(in, *document, "readyState", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return internals.string(&d == internals.document ? internals.main_world().ready_state : "complete");
    });
    for (std::string_view const name : { "characterSet", "charset", "inputEncoding" })
        document_getter(in, *document, name, [](Realm::Internals& internals, dom::Document& d) -> Native { return internals.string(d.encoding); });
    document_getter(in, *document, "contentType", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return internals.string(&d == internals.document ? internals.document_content_type : d.content_type);
    });
    document_getter(in, *document, "compatMode", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return internals.string(d.quirks_mode == dom::QuirksMode::Yes ? "BackCompat" : "CSS1Compat");
    });
    document_getter(in, *document, "doctype", [](Realm::Internals& internals, dom::Document& d) -> Native {
        for (dom::Node* child : d.children()) {
            if (child->type() == dom::NodeType::DocumentType)
                return js::Value::object(internals.wrap(*child));
        }
        return js::Value::null();
    });
    define_getter(
        in, *document, "cookie",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<dom::Document*> const d = this_document(interp, this_value);
            if (!d)
                return std::nullopt;
            // A document sandboxed into an opaque origin has no cookies to read
            // or write: document.cookie is a SecurityError there.
            if ((internals_of(interp).sandbox_flags & sandboxing::origin) || internals_of(interp).url.scheme == "data")
                return internals_of(interp).throw_dom_exception("SecurityError", "The document is sandboxed and lacks the 'allow-same-origin' flag.");
            return internals_of(interp).string(cookie_string(internals_of(interp)));
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<dom::Document*> const d = this_document(interp, this_value);
            if (!d)
                return std::nullopt;
            if ((internals_of(interp).sandbox_flags & sandboxing::origin) || internals_of(interp).url.scheme == "data")
                return internals_of(interp).throw_dom_exception("SecurityError", "The document is sandboxed and lacks the 'allow-same-origin' flag.");
            std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            set_cookie(internals_of(interp), *text);
            return js::Value::undefined();
        });
    document_getter(in, *document, "referrer", [](Realm::Internals& internals, dom::Document& d) -> Native {
        Realm::Internals const& main = internals.main_world();
        return internals.string(&d == main.document ? main.referrer : std::string());
    });
    // document.domain (HTML §7.1.3): the effective domain of the document's
    // origin, and setting it to its own host or a suffix of it that is not a
    // public suffix, after which the document is same origin-domain only with
    // documents that set the same. A document with no window of its own, or
    // with an opaque origin, has nothing to relax.
    define_getter(
        in, *document, "domain",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<dom::Document*> const d = this_document(interp, this_value);
            if (!d)
                return std::nullopt;
            Realm::Internals& internals = internals_of(interp);
            if (internals.origin_url.serialize_origin() == "null")
                return internals.string("");
            return internals.string(internals.domain.value_or(internals.origin_url.serialize_host()));
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<dom::Document*> const d = this_document(interp, this_value);
            if (!d)
                return std::nullopt;
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            if (*d != internals.document)
                return internals.throw_dom_exception("SecurityError", "Failed to set the 'domain' property on 'Document': Assignment is forbidden for this document.");
            if (internals.sandbox_flags & sandboxing::document_domain)
                return internals.throw_dom_exception("SecurityError", "Failed to set the 'domain' property on 'Document': Assignment is forbidden for sandboxed iframes.");
            if (internals.origin_url.serialize_origin() == "null")
                return internals.throw_dom_exception("SecurityError", "Failed to set the 'domain' property on 'Document': Assignment is forbidden for this document.");
            std::string const original = internals.domain.value_or(internals.origin_url.serialize_host());
            // The value as a host alone: no port, path, query or credentials.
            bool const bare = text->find_first_of("/?#@\\") == std::string::npos && (text->find(':') == std::string::npos || text->starts_with('['));
            std::optional<net::Url> const parsed = bare ? net::parse_url("http://" + *text + "/") : std::nullopt;
            bool const plain_host = parsed && !parsed->port && parsed->serialize(true) == "http://" + parsed->serialize_host() + "/";
            std::string const host = plain_host ? parsed->serialize_host() : std::string();
            bool const host_is_address = plain_host && (parsed->host_kind == net::Url::HostKind::Ipv4 || parsed->host_kind == net::Url::HostKind::Ipv6);
            bool const original_is_address = !internals.domain
                && (internals.origin_url.host_kind == net::Url::HostKind::Ipv4 || internals.origin_url.host_kind == net::Url::HostKind::Ipv6);
            // "is a registrable domain suffix of or is equal to" (HTML §7.1.3).
            bool allowed = !host.empty() && host == original;
            if (!allowed && !host.empty() && !host_is_address && !original_is_address && original.size() > host.size()
                && original.ends_with("." + host))
                allowed = host.size() >= net::registrable_domain(original).size();
            if (!allowed)
                return internals.throw_dom_exception("SecurityError",
                    "Failed to set the 'domain' property on 'Document': '" + *text + "' is not a suffix of '" + original + "'.");
            // An origin with an agent cluster of its own is reached by no other.
            agent_cluster_of(internals);
            if (!internals.main_world().origin_keyed)
                internals.domain = host;
            return js::Value::undefined();
        });
    document_getter(in, *document, "lastModified", [](Realm::Internals& internals, dom::Document&) -> Native { return internals.string("01/01/1970 00:00:00"); });
    // (A document no window shows is hidden, whatever the page is.)
    document_getter(in, *document, "hidden", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return js::Value::boolean(&d != internals.document || !internals.page_visible());
    });
    document_getter(in, *document, "visibilityState", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return internals.string(&d == internals.document && internals.page_visible() ? "visible" : "hidden");
    });
    // The document's own reflections, which read and write a content
    // attribute of another element: dir is the root element's, and the
    // colour attributes are the body element's (HTML §3.1.1, §16.3.3).
    // With no such element there is nothing to read and nowhere to write.
    document_accessor(
        in, *document, "dir",
        [](Realm::Internals& internals, dom::Document& d) -> Native {
            dom::Element* html = document_element(d);
            if (!html)
                return internals.string("");
            std::string const value = ascii_lower(attribute_or_empty(*html, "dir"));
            bool const known = value == "ltr" || value == "rtl" || value == "auto";
            return internals.string(known && html->has_attribute("dir") ? value : "");
        },
        [](Realm::Internals& internals, dom::Document& d, js::Value const& value) -> Native {
            std::optional<std::string> text = internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            if (dom::Element* html = document_element(d))
                set_attribute(internals, *html, "dir", std::move(*text));
            return js::Value::undefined();
        });
    for (auto const& [property, attribute] : { std::pair<std::string_view, std::string_view> { "fgColor", "text" },
             { "linkColor", "link" }, { "vlinkColor", "vlink" }, { "alinkColor", "alink" }, { "bgColor", "bgcolor" } }) {
        std::string const name(attribute);
        document_accessor(
            in, *document, property,
            [name](Realm::Internals& internals, dom::Document& d) -> Native {
                dom::Element* body = body_element(d);
                return internals.string(body ? attribute_or_empty(*body, name) : "");
            },
            [name](Realm::Internals& internals, dom::Document& d, js::Value const& value) -> Native {
                // [LegacyNullToEmptyString]: null writes the empty string.
                std::optional<std::string> text
                    = value.is_null() ? std::optional<std::string>("") : internals.to_utf8(value);
                if (!text)
                    return std::nullopt;
                if (dom::Element* body = body_element(d))
                    set_attribute(internals, *body, name, std::move(*text));
                return js::Value::undefined();
            });
    }
    document_accessor(
        in, *document, "designMode",
        [](Realm::Internals& internals, dom::Document&) -> Native { return internals.string(internals.design_mode ? "on" : "off"); },
        [](Realm::Internals& internals, dom::Document&, js::Value const& value) -> Native {
            // "on" or "off" in any case; anything else is ignored (HTML §7.7.2).
            std::optional<std::string> const text = internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            if (ascii_ci_equals(*text, "on"))
                internals.design_mode = true;
            else if (ascii_ci_equals(*text, "off"))
                internals.design_mode = false;
            return js::Value::undefined();
        });
    document_getter(in, *document, "activeElement", [](Realm::Internals& internals, dom::Document& d) -> Native {
        // The focused element as this document sees it; with none here, the
        // body, else the root element (HTML §6.6.6).
        if (&d == internals.document) {
            if (dom::Element const* const focused = active_element(internals))
                return js::Value::object(internals.wrap(const_cast<dom::Element&>(*focused)));
        }
        if (dom::Node* const body = body_element(d))
            return internals.realm.wrap_or_null(body);
        return internals.realm.wrap_or_null(document_element(d));
    });
    document_getter(in, *document, "scrollingElement", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return internals.realm.wrap_or_null(d.quirks_mode == dom::QuirksMode::Yes ? static_cast<dom::Node*>(body_element(d)) : document_element(d));
    });
    document_getter(in, *document, "currentScript", [](Realm::Internals& internals, dom::Document&) -> Native {
        return internals.realm.wrap_or_null(internals.current_script);
    });
    document_getter(in, *document, "fullscreenElement", [](Realm::Internals& internals, dom::Document&) -> Native { return fullscreen_element(internals); });
    document_getter(in, *document, "pointerLockElement", [](Realm::Internals&, dom::Document&) -> Native { return js::Value::null(); });
    document_getter(in, *document, "fullscreenEnabled", [](Realm::Internals& internals, dom::Document&) -> Native {
        return js::Value::boolean(fullscreen_enabled(internals));
    });
    // The prefixed names pages still write (Fullscreen §5, legacy).
    for (std::string_view const name : { "webkitFullscreenElement", "webkitCurrentFullScreenElement" })
        document_getter(in, *document, name, [](Realm::Internals& internals, dom::Document&) -> Native { return fullscreen_element(internals); });
    document_getter(in, *document, "webkitFullscreenEnabled", [](Realm::Internals& internals, dom::Document&) -> Native {
        return js::Value::boolean(fullscreen_enabled(internals));
    });
    document_getter(in, *document, "webkitIsFullScreen", [](Realm::Internals& internals, dom::Document&) -> Native {
        return js::Value::boolean(!fullscreen_element(internals).is_null());
    });
    // Prerendering (Speculation Rules, Prerendering Revamped §3.1): no
    // document here is loaded ahead of being shown.
    document_getter(in, *document, "prerendering", [](Realm::Internals&, dom::Document&) -> Native { return js::Value::boolean(false); });
    // Picture-in-Picture: no window of this engine floats a video yet.
    document_getter(in, *document, "pictureInPictureEnabled", [](Realm::Internals&, dom::Document&) -> Native { return js::Value::boolean(false); });
    document_getter(in, *document, "pictureInPictureElement", [](Realm::Internals&, dom::Document&) -> Native { return js::Value::null(); });
    document_getter(in, *document, "styleSheets", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return style_sheet_list(internals, d);
    });
    // FontFaceSet (CSS Font Loading §4), an EventTarget and a set with
    // nothing in it: the page's fonts are loaded by the layout — each when
    // its text first needs it — so ready is already so, and load() answers
    // at once with no faces, having asked for the ones its font and text
    // name: what a page does to have a font there before it draws with it
    // on a canvas, where no layout would ask.
    js::Object* font_face_set = define_interface(in, "FontFaceSet", in.prototype("EventTarget"));
    define_getter(in, *font_face_set, "status", [](js::Interpreter& interp, js::Value const&, Args) -> Native { return internals_of(interp).string("loaded"); });
    define_promise_getter(in, *font_face_set, "ready", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native { return resolved_promise(interp, this_value); });
    define_operation(interpreter, *font_face_set, "check", 1, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::boolean(true); });
    define_promise_operation(interpreter, *font_face_set, "load", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const font = internals.to_utf8(args.empty() ? js::Value::undefined() : args[0]);
        if (!font)
            return std::nullopt;
        std::string text = " ";
        if (args.size() > 1 && !args[1].is_undefined()) {
            std::optional<std::string> const given = internals.to_utf8(args[1]);
            if (!given)
                return std::nullopt;
            text = *given;
        }
        auto const ask = [&font, &text] {
            std::optional<css::FontShorthandValue> const parsed = css::parse_font_shorthand_text(*font, 16);
            if (!parsed)
                return;
            text::FontRequest request;
            request.families = parsed->families;
            request.weight = parsed->weight;
            request.italic = parsed->italic;
            request.stretch = parsed->stretch;
            text::FontStack const& stack = text::FontManager::instance().resolve(request);
            (void)stack.primary();
            for (char32_t const c : decode_utf8(text))
                (void)stack.glyph_for(c);
        };
        if (internals.hooks.with_fonts)
            internals.hooks.with_fonts(ask);
        else
            ask();
        return resolved_promise(interp, js::Value::object(interp.new_array()));
    });
    // A set of the FontFaces scripts add (FontFace.cpp).
    install_font_face_set_members(in, *font_face_set);
    static constexpr std::string_view font_face_set_event_types[] = { "loading", "loadingdone", "loadingerror" };
    define_event_handlers(in, *font_face_set, font_face_set_event_types);
    document_getter(in, *document, "fonts", [](Realm::Internals& internals, dom::Document&) -> Native {
        return js::Value::object(same_object(internals, "document.fonts", [&] {
            return internals.interpreter.heap().allocate<EventTargetObject>(internals.prototype("FontFaceSet"));
        }));
    });
    document_getter(in, *document, "implementation", [](Realm::Internals& internals, dom::Document&) -> Native {
        js::Heap::NoCollect const no_collect(internals.interpreter.heap());
        js::Object* implementation = internals.interpreter.heap().allocate<PlainPlatformObject>(internals.prototype("DOMImplementation"), internals.realm_record);
        return js::Value::object(implementation);
    });

    // The element collections.
    document_getter(in, *document, "forms", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return collection_of(internals, d, "forms", false, [](dom::Element& e) { return e.is_html("form"); });
    });
    document_getter(in, *document, "images", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return collection_of(internals, d, "images", false, [](dom::Element& e) { return e.is_html("img"); });
    });
    document_getter(in, *document, "links", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return collection_of(internals, d, "links", true, [](dom::Element& e) { return (e.is_html("a") || e.is_html("area")) && e.has_attribute("href"); });
    });
    document_getter(in, *document, "anchors", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return collection_of(internals, d, "anchors", true, [](dom::Element& e) { return e.is_html("a") && e.has_attribute("name"); });
    });
    document_getter(in, *document, "scripts", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return collection_of(internals, d, "scripts", false, [](dom::Element& e) { return e.is_html("script"); });
    });
    document_getter(in, *document, "embeds", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return collection_of(internals, d, "embeds", false, [](dom::Element& e) { return e.is_html("embed"); });
    });
    document_getter(in, *document, "plugins", [](Realm::Internals& internals, dom::Document& d) -> Native {
        return collection_of(internals, d, "embeds", false, [](dom::Element& e) { return e.is_html("embed"); });
    });
    document_getter(in, *document, "all", [](Realm::Internals& internals, dom::Document& d) -> Native {
        // The all exotic object (HTML §3.1.2): every element, rooted at the
        // document, wearing [[IsHTMLDDA]] so a script's `x !== document.all`
        // — a common "is this really absent" guard — still lets a genuine
        // undefined through instead of falling into whatever `x` was not.
        Native collection = same_live_collection(
            internals, d, "all", "HTMLCollection",
            [](Realm::Internals&, dom::Node& root, std::vector<dom::Node*>& out) {
                std::vector<dom::Node*> descendants;
                collect_descendants(root, descendants);
                for (dom::Node* node : descendants) {
                    if (node->is_element())
                        out.push_back(node);
                }
            },
            true, Naming::All);
        if (collection)
            collection->as_object()->set_html_dda();
        return collection;
    });

    // Creating nodes.
    document_method(in, *document, "createElement", 1, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        if (!is_valid_element_name(*name))
            return internals.throw_dom_exception("InvalidCharacterError", "The tag name provided ('" + *name + "') is not a valid name.");
        // DOM §4.5: an HTML document's names are lowercased, and an XML
        // document other than XHTML makes elements of no namespace.
        std::string const local = d.xml ? *name : ascii_lower(*name);
        std::string const& type = &d == internals.document ? internals.document_content_type : d.content_type;
        if (d.xml && type != "application/xhtml+xml")
            return js::Value::object(internals.wrap(*d.create<dom::Element>("", local)));
        // A name the page has defined is made by running its own class, so
        // that what comes back is already one of its elements.
        if (custom_element_definition(internals, local) != nullptr)
            return construct_custom_element(internals, local);
        dom::Element* element = d.create<dom::Element>(std::string(dom::ns::html), local);
        element->of_extension = internals.world_of != nullptr;
        return js::Value::object(internals.wrap(*element));
    });
    document_method(in, *document, "createElementNS", 2, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        js::Value const namespace_value = js::argument(args, 0);
        std::optional<std::string> const namespace_uri = namespace_value.is_nullish() ? std::optional<std::string>("") : internals.to_utf8(namespace_value);
        std::optional<std::string> const qualified = internals.to_utf8(js::argument(args, 1));
        if (!namespace_uri || !qualified)
            return std::nullopt;
        ExtractedName const name = validate_and_extract(*namespace_uri, *qualified, true);
        if (!name.error.empty())
            return internals.throw_dom_exception(name.error, "The qualified name provided ('" + *qualified + "') is not valid in this namespace.");
        dom::Element* element = d.create<dom::Element>(name.namespace_uri, name.local_name);
        element->set_prefix(name.prefix);
        element->of_extension = internals.world_of != nullptr;
        return js::Value::object(internals.wrap(*element));
    });
    document_method(in, *document, "createTextNode", 1, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        std::optional<std::string> data = internals.to_utf8(js::argument(args, 0));
        if (!data)
            return std::nullopt;
        dom::Text* text = d.create<dom::Text>();
        text->data = std::move(*data);
        return js::Value::object(internals.wrap(*text));
    });
    document_method(in, *document, "createComment", 1, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        std::optional<std::string> data = internals.to_utf8(js::argument(args, 0));
        if (!data)
            return std::nullopt;
        dom::Comment* comment = d.create<dom::Comment>();
        comment->data = std::move(*data);
        return js::Value::object(internals.wrap(*comment));
    });
    document_method(in, *document, "createCDATASection", 1, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        std::optional<std::string> data = internals.to_utf8(js::argument(args, 0));
        if (!data)
            return std::nullopt;
        if (!d.xml)
            return internals.throw_dom_exception("NotSupportedError", "This operation is not supported for HTML documents.");
        if (data->find("]]>") != std::string::npos)
            return internals.throw_dom_exception("InvalidCharacterError", "String cannot contain ']]>' since that is the end delimiter of a CData section.");
        dom::Text* section = d.create<dom::Text>();
        section->cdata_section = true;
        section->data = std::move(*data);
        return js::Value::object(internals.wrap(*section));
    });
    document_method(in, *document, "createProcessingInstruction", 2, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        std::optional<std::string> target = internals.to_utf8(js::argument(args, 0));
        if (!target)
            return std::nullopt;
        std::optional<std::string> data = internals.to_utf8(js::argument(args, 1));
        if (!data)
            return std::nullopt;
        if (!is_xml_name(*target))
            return internals.throw_dom_exception("InvalidCharacterError", "The target provided ('" + *target + "') is not a valid name.");
        if (data->find("?>") != std::string::npos)
            return internals.throw_dom_exception("InvalidCharacterError", "The data provided contains '?>'.");
        dom::ProcessingInstruction* instruction = d.create<dom::ProcessingInstruction>();
        instruction->target = std::move(*target);
        instruction->data = std::move(*data);
        return js::Value::object(internals.wrap(*instruction));
    });
    document_method(in, *document, "createDocumentFragment", 0, [](Realm::Internals& internals, dom::Document& d, Args) -> Native {
        return js::Value::object(internals.wrap(*d.create<dom::DocumentFragment>()));
    });
    // createAttribute / createAttributeNS (DOM §4.5): an Attr of no element.
    document_method(in, *document, "createAttribute", 1, [](Realm::Internals& internals, dom::Document&, Args args) -> Native {
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        if (name->empty() || name->find_first_of(std::string_view("\t\n\f\r />=\0", 9)) != std::string::npos)
            return internals.throw_dom_exception("InvalidCharacterError", "The localName provided ('" + *name + "') is not a valid attribute name.");
        return new_attr(internals, "", "", ascii_lower(*name), "");
    });
    document_method(in, *document, "createAttributeNS", 2, [](Realm::Internals& internals, dom::Document&, Args args) -> Native {
        js::Value const space = js::argument(args, 0);
        std::optional<std::string> namespace_uri = space.is_nullish() ? std::optional<std::string>("") : internals.to_utf8(space);
        if (!namespace_uri)
            return std::nullopt;
        std::optional<std::string> const qualified_name = internals.to_utf8(js::argument(args, 1));
        if (!qualified_name)
            return std::nullopt;
        ExtractedName name = validate_and_extract(std::move(*namespace_uri), *qualified_name);
        if (!name.error.empty())
            return internals.throw_dom_exception(name.error, "'" + *qualified_name + "' is not a valid attribute name in the namespace '" + name.namespace_uri + "'");
        return new_attr(internals, std::move(name.namespace_uri), std::move(name.prefix), std::move(name.local_name), "");
    });
    document_method(in, *document, "createEvent", 1, [](Realm::Internals& internals, dom::Document&, Args args) -> Native {
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        std::string const lower = ascii_lower(*name);
        std::string interface;
        if (lower == "event" || lower == "events" || lower == "htmlevents" || lower == "svgevents")
            interface = "Event";
        else if (lower == "customevent")
            interface = "CustomEvent";
        else if (lower == "mouseevent" || lower == "mouseevents")
            interface = "MouseEvent";
        else if (lower == "keyboardevent")
            interface = "KeyboardEvent";
        else if (lower == "uievent" || lower == "uievents")
            interface = "UIEvent";
        else if (lower == "focusevent")
            interface = "FocusEvent";
        else if (lower == "messageevent")
            interface = "MessageEvent";
        else if (lower == "hashchangeevent")
            interface = "HashChangeEvent";
        else if (lower == "beforeunloadevent")
            interface = "BeforeUnloadEvent";
        else if (lower == "compositionevent")
            interface = "CompositionEvent";
        else if (lower == "dragevent")
            interface = "DragEvent";
        else if (lower == "storageevent")
            interface = "StorageEvent";
        else
            return internals.throw_dom_exception("NotSupportedError", "The provided event type ('" + *name + "') is invalid.");
        EventObject* event = internals.new_event(interface, "", false, false);
        event->initialized = false;
        return js::Value::object(event);
    });
    document_method(in, *document, "createRange", 0, [](Realm::Internals& internals, dom::Document& d, Args) -> Native {
        return new_range(internals, d);
    });
    document_method(in, *document, "createTreeWalker", 1, [](Realm::Internals& internals, dom::Document&, Args args) -> Native {
        return new_tree_walker(internals, args);
    });
    document_method(in, *document, "createNodeIterator", 1, [](Realm::Internals& internals, dom::Document&, Args args) -> Native {
        return new_node_iterator(internals, args);
    });
    document_method(in, *document, "importNode", 1, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        dom::Node* node = internals.realm.node_of(js::argument(args, 0));
        if (!node)
            return internals.interpreter.throw_type_error("parameter 1 is not of type 'Node'");
        if (node->type() == dom::NodeType::Document)
            return internals.throw_dom_exception("NotSupportedError", "The node provided is a document, which may not be imported.");
        if (node->is_shadow_root())
            return internals.throw_dom_exception("NotSupportedError", "The node provided is a shadow root, which may not be imported.");
        bool const deep = js::Interpreter::to_boolean(js::argument(args, 1));
        dom::Node* clone = deep ? dom::clone_subtree(*node, d) : clone_node(internals, *node, false);
        copy_element_state(internals, *node, *clone);
        internals.adopt_into(d, *clone);
        custom_elements_cloned(internals, *clone);
        return js::Value::object(internals.wrap(*clone));
    });
    document_method(in, *document, "adoptNode", 1, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        dom::Node* node = internals.realm.node_of(js::argument(args, 0));
        if (!node)
            return internals.interpreter.throw_type_error("parameter 1 is not of type 'Node'");
        if (node->type() == dom::NodeType::Document)
            return internals.throw_dom_exception("NotSupportedError", "The node provided is a document, which may not be adopted.");
        if (node->is_shadow_root())
            return internals.throw_dom_exception("HierarchyRequestError", "The node provided is a shadow root, which may not be adopted.");
        internals.adopt_into(d, *node);
        internals.realm.note_mutation();
        return js::Value::object(internals.wrap(*node));
    });

    // Finding elements.
    document_method(in, *document, "getElementById", 1, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        std::optional<std::string> const id = internals.to_utf8(js::argument(args, 0));
        if (!id)
            return std::nullopt;
        return internals.realm.wrap_or_null(element_by_id(d, *id));
    });
    document_method(in, *document, "getElementsByName", 1, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        return live_collection(
            internals, d, "NodeList",
            [name = *name](Realm::Internals&, dom::Node& root, std::vector<dom::Node*>& out) {
                std::vector<dom::Node*> descendants;
                collect_descendants(root, descendants);
                for (dom::Node* node : descendants) {
                    if (!node->is_element() || !static_cast<dom::Element&>(*node).is_html())
                        continue;
                    dom::Attr const* const attribute = static_cast<dom::Element&>(*node).find_attribute("name");
                    if (attribute != nullptr && attribute->value == name)
                        out.push_back(node);
                }
            },
            true, Naming::None);
    });
    // elementFromPoint and elementsFromPoint (CSSOM View §5): the element
    // the host finds uppermost at a viewport point, null outside the
    // viewport; the list is that element and the ones it is drawn inside,
    // the topmost first, the root last.
    document_method(in, *document, "elementFromPoint", 2, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        return from_point(internals, d, args, false);
    });
    document_method(in, *document, "elementsFromPoint", 2, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        return from_point(internals, d, args, true);
    });
    document_method(in, *document, "caretRangeFromPoint", 0, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        return caret_from_point(internals, d, args, true);
    });
    document_method(in, *document, "caretPositionFromPoint", 2, [](Realm::Internals& internals, dom::Document& d, Args args) -> Native {
        return caret_from_point(internals, d, args, false);
    });
    install_caret_position(in);
    // hasFocus() (HTML §6.6.6): the focus is in this document, or in a frame
    // of it; a document made by a script and shown nowhere has none.
    document_method(in, *document, "hasFocus", 0, [](Realm::Internals& internals, dom::Document& d, Args) -> Native {
        return js::Value::boolean(&d == internals.document && document_has_focus(internals));
    });
    // The Storage Access API: a document has its cookies when it is the page
    // or on the page's host — the jar is closed to every other frame, the
    // third parties — and asking for them changes nothing here, so a frame
    // that has none is refused.
    document_promise_method(in, *document, "hasStorageAccess", 0, [](Realm::Internals& internals, dom::Document&, Args) -> Native {
        return resolved_promise(internals.interpreter, js::Value::boolean(has_storage_access(internals)));
    });
    document_promise_method(in, *document, "requestStorageAccess", 0, [](Realm::Internals& internals, dom::Document&, Args) -> Native {
        if (has_storage_access(internals))
            return resolved_promise(internals.interpreter, js::Value::undefined());
        return rejected_promise(internals.interpreter,
            dom_exception_value(internals, "NotAllowedError", "A frame of another site is not given the page's cookies."));
    });
    install_editing(in, *document);
    document_promise_method(in, *document, "exitFullscreen", 0, [](Realm::Internals& internals, dom::Document&, Args) -> Native {
        return exit_fullscreen_promise(internals);
    });
    for (std::string_view const name : { "webkitExitFullscreen", "webkitCancelFullScreen" }) {
        document_method(in, *document, name, 0, [](Realm::Internals& internals, dom::Document&, Args) -> Native {
            Native const promise = exit_fullscreen_promise(internals);
            if (!promise)
                return std::nullopt;
            if (promise->is_object())
                if (auto* made = dynamic_cast<js::PromiseObject*>(promise->as_object()))
                    made->set_handled();
            return js::Value::undefined();
        });
    }
    document_promise_method(in, *document, "exitPictureInPicture", 0, [](Realm::Internals& internals, dom::Document&, Args) -> Native {
        return rejected_promise(internals.interpreter,
            dom_exception_value(internals, "InvalidStateError", "There is no Picture-in-Picture element in this document."));
    });
    document_method(in, *document, "startViewTransition", 0, [](Realm::Internals& internals, dom::Document&, Args args) -> Native {
        return start_view_transition(internals, args);
    });
    install_view_transition(in);
    document_method(in, *document, "exitPointerLock", 0, [](Realm::Internals&, dom::Document&, Args) -> Native { return js::Value::undefined(); });
    // The window's selection, the same object getSelection() hands out; null
    // for a document no window shows (Selection API §5).
    document_method(in, *document, "getSelection", 0, [](Realm::Internals& internals, dom::Document& d, Args) -> Native {
        return &d == internals.document ? selection_of(internals) : js::Value::null();
    });

    // document.write (HTML §8.4.3). While a parser runs a script the text
    // goes at the insertion point and is parsed next; on a parser a script
    // opened it goes at the end and is parsed now; on a document that has
    // none it opens one first, which empties the document.
    // The parser written to is the page's, and so are the scripts it finds,
    // whichever of the document's script worlds writes.
    auto const write = [](bool newline) {
        return [newline](Realm::Internals& writer, dom::Document& d, Args args) -> Native {
            std::string text;
            for (js::Value const& argument : args) {
                std::optional<std::string> const piece = writer.to_utf8(argument);
                if (!piece)
                    return std::nullopt;
                text += *piece;
            }
            Realm::Internals& internals = writer.main_world();
            js::Interpreter::RealmScope const inside(internals.interpreter, internals.realm_record);
            if (newline)
                text += '\n';
            if (&d != internals.document) {
                internals.console("warn", "document.write on a document no window shows is not supported; the text was dropped");
                return js::Value::undefined();
            }
            if (internals.parser_aborted || internals.ignores_opens())
                return js::Value::undefined();
            if (internals.active_parser) {
                internals.active_parser->insert_input(decode_utf8(text));
                return js::Value::undefined();
            }
            // With no parser to take it the text would replace the document:
            // not from a script that was fetched, or a module.
            if (!internals.scripted_parser && internals.ignore_destructive_writes > 0)
                return js::Value::undefined();
            if (!internals.scripted_parser)
                open_scripted_parser(internals);
            if (std::shared_ptr<ScriptedParser> const parser = internals.scripted_parser) {
                parser->tokenizer.input().append(decode_utf8(text));
                run_scripted_parser(internals);
            }
            return js::Value::undefined();
        };
    };
    document_method(in, *document, "write", 0, write(false));
    document_method(in, *document, "writeln", 0, write(true));
    // document.open() (§8.4.1): the document is emptied and given a parser
    // that reads what is written until close(). Called from a script a
    // parser is running, it does nothing.
    document_method(in, *document, "open", 0, [](Realm::Internals& internals, dom::Document& d, Args) -> Native {
        if (d.xml)
            return internals.throw_dom_exception("InvalidStateError", "An XML document cannot be opened for writing.");
        Realm::Internals& page = internals.main_world();
        if (&d == page.document && !page.active_parser && !page.parser_aborted && !page.ignores_opens()) {
            js::Interpreter::RealmScope const inside(page.interpreter, page.realm_record);
            // One of another origin may not, whatever document.domain says.
            if (Realm::Internals* const entered = page.agent.entry_realm;
                entered != nullptr && !same_origin(document_origin(entered->main_world()), document_origin(page)))
                return internals.throw_dom_exception("SecurityError", "Failed to execute 'open' on 'Document': the document is of another origin.");
            top_layer_removed(d); // what was open goes with the old contents
            // Nor does its window go on to another document.
            if (page.holder != nullptr) {
                page.holder->frame_navigations.erase(page.frame_element);
                for (ChildFrame& listed : page.holder->child_frames)
                    listed.opened_by_script = listed.opened_by_script || listed.container == page.frame_element;
                page.holder->load_settled();
            }
            open_scripted_parser(page);
        }
        return js::Value::object(internals.wrap(d));
    });
    // document.close() (§8.4.2): the end of what a script-opened parser is
    // given; the document then finishes as a parsed one does.
    document_method(in, *document, "close", 0, [](Realm::Internals& internals, dom::Document& d, Args) -> Native {
        if (d.xml)
            return internals.throw_dom_exception("InvalidStateError", "An XML document is not open for writing.");
        Realm::Internals& page = internals.main_world();
        if (&d != page.document)
            return js::Value::undefined();
        if (std::shared_ptr<ScriptedParser> const parser = page.scripted_parser) {
            js::Interpreter::RealmScope const inside(page.interpreter, page.realm_record);
            parser->tokenizer.input().set_open(false);
            run_scripted_parser(page);
        }
        return js::Value::undefined();
    });
    document_method(in, *document, "clear", 0, [](Realm::Internals&, dom::Document&, Args) -> Native { return js::Value::undefined(); });
    document_method(in, *document, "captureEvents", 0, [](Realm::Internals&, dom::Document&, Args) -> Native { return js::Value::undefined(); });
    document_method(in, *document, "releaseEvents", 0, [](Realm::Internals&, dom::Document&, Args) -> Native { return js::Value::undefined(); });

    // DOMImplementation.
    js::Object* implementation = define_interface(in, "DOMImplementation", nullptr);
    define_operation(interpreter, *implementation, "createHTMLDocument", 0, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> title;
        if (!args.empty() && !args[0].is_undefined()) {
            title = internals.to_utf8(args[0]);
            if (!title)
                return std::nullopt;
        }
        dom::Document& d = new_extra_document(internals);
        std::string markup = "<!DOCTYPE html><html><head>";
        if (title) {
            markup += "<title></title>";
        }
        markup += "</head><body></body></html>";
        html::parse_document_into(d, decode_utf8(markup));
        if (title) {
            std::vector<dom::Node*> descendants;
            collect_descendants(d, descendants);
            for (dom::Node* n : descendants) {
                if (n->is_element() && static_cast<dom::Element*>(n)->is_html("title")) {
                    dom::Text* text = d.create<dom::Text>();
                    text->data = *title;
                    n->append_child(*text);
                    break;
                }
            }
        }
        return js::Value::object(internals.wrap(d));
    });
    // An XML document holding the doctype given, then the element named
    // (DOM §4.5.1).
    define_operation(interpreter, *implementation, "createDocument", 2, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        js::Value const namespace_value = js::argument(args, 0);
        std::optional<std::string> const namespace_uri = namespace_value.is_nullish() ? std::optional<std::string>("") : internals.to_utf8(namespace_value);
        if (!namespace_uri)
            return std::nullopt;
        js::Value const name_value = js::argument(args, 1);
        std::optional<std::string> const qualified = name_value.is_null() ? std::optional<std::string>("") : internals.to_utf8(name_value);
        if (!qualified)
            return std::nullopt;
        dom::Node* doctype = nullptr;
        if (js::Value const doctype_value = js::argument(args, 2); !doctype_value.is_nullish()) {
            doctype = internals.realm.node_of(doctype_value);
            if (!doctype || doctype->type() != dom::NodeType::DocumentType)
                return interp.throw_type_error("Failed to execute 'createDocument': parameter 3 is not of type 'DocumentType'.");
        }
        std::optional<ExtractedName> name;
        if (!qualified->empty()) {
            name = validate_and_extract(*namespace_uri, *qualified, true);
            if (!name->error.empty())
                return internals.throw_dom_exception(name->error, "The qualified name provided ('" + *qualified + "') is not valid in this namespace.");
        }
        dom::Document& d = new_extra_document(internals);
        d.xml = true;
        d.content_type = *namespace_uri == dom::ns::html ? "application/xhtml+xml"
            : *namespace_uri == dom::ns::svg                ? "image/svg+xml"
                                                            : "application/xml";
        if (doctype) {
            internals.adopt_into(d, *doctype);
            d.append_child(*doctype);
        }
        if (name) {
            dom::Element* const root = d.create<dom::Element>(name->namespace_uri, name->local_name);
            root->set_prefix(name->prefix);
            d.append_child(*root);
        }
        return js::Value::object(internals.wrap(d));
    });
    define_operation(interpreter, *implementation, "createDocumentType", 3, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> name = internals.to_utf8(js::argument(args, 0));
        std::optional<std::string> public_id = internals.to_utf8(js::argument(args, 1));
        std::optional<std::string> system_id = internals.to_utf8(js::argument(args, 2));
        if (!name || !public_id || !system_id)
            return std::nullopt;
        dom::DocumentType* doctype = internals.document->create<dom::DocumentType>();
        doctype->name = std::move(*name);
        doctype->public_identifier = std::move(*public_id);
        doctype->system_identifier = std::move(*system_id);
        return js::Value::object(internals.wrap(*doctype));
    });
    define_operation(interpreter, *implementation, "hasFeature", 0, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::boolean(true); });

    // DOMParser: parseFromString makes a document of its own, with
    // scripting off, as the specification says.
    js::Object* dom_parser = define_interface(in, "DOMParser", nullptr,
        [](js::Interpreter& interp, Args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            return js::Value::object(interp.heap().allocate<PlainPlatformObject>(internals.prototype("DOMParser"), internals.realm_record));
        });
    define_operation(interpreter, *dom_parser, "parseFromString", 2, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
        std::optional<std::string> const type = internals.to_utf8(js::argument(args, 1));
        if (!text || !type)
            return std::nullopt;
        bool const as_xml = *type == "text/xml" || *type == "application/xml" || *type == "application/xhtml+xml" || *type == "image/svg+xml";
        if (!as_xml && *type != "text/html")
            return interp.throw_type_error("Failed to execute 'parseFromString' on 'DOMParser': The provided value '" + *type + "' is not a valid enum value of type DOMParserSupportedType.");
        dom::Document& d = new_extra_document(internals);
        d.url = internals.url.serialize();
        if (as_xml) {
            // What is not well formed is a document that says so.
            d.content_type = *type;
            xml::Options options;
            options.on_error = xml::OnError::ReplaceWithNotice;
            (void)xml::parse_into(d, decode_utf8(*text), options);
        } else {
            html::parse_document_into(d, decode_utf8(*text));
        }
        return js::Value::object(internals.wrap(d));
    });

    // XMLSerializer (DOM Parsing and Serialization §3.2): the XML text of a
    // node — what a page writes a fragment out as before handing it to
    // insertAdjacentHTML.
    js::Object* xml_serializer = define_interface(in, "XMLSerializer", nullptr,
        [](js::Interpreter& interp, Args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            return js::Value::object(interp.heap().allocate<PlainPlatformObject>(internals.prototype("XMLSerializer"), internals.realm_record));
        });
    define_operation(interpreter, *xml_serializer, "serializeToString", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        NodeWrapper* const wrapper = internals.wrapper_of(js::argument(args, 0));
        if (wrapper == nullptr)
            return interp.throw_type_error("Failed to execute 'serializeToString' on 'XMLSerializer': parameter 1 is not of type 'Node'.");
        return internals.string(html::serialize_xml(wrapper->node()));
    });

    // Document.parseHTMLUnsafe(html) (HTML §8.5.2): a document parsed from
    // a string with scripting off and declarative shadow roots allowed.
    if (std::optional<js::Value> const document_interface = interpreter.get(*interpreter.global(), interpreter.key("Document"));
        document_interface && document_interface->is_object()) {
        define_operation(interpreter, *document_interface->as_object(), "parseHTMLUnsafe", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            dom::Document& d = new_extra_document(internals);
            d.allow_declarative_shadow_roots = true;
            html::parse_document_into(d, decode_utf8(*text));
            return js::Value::object(internals.wrap(d));
        });
    }
}

}
