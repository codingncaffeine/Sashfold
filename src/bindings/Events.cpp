#include "bindings/Internal.h"
#include "bindings/NodeSupport.h"
#include "js/Runtime.h"
#include "svg/Smil.h"

// Events (DOM §2): the dispatch algorithm over the capture, target and
// bubble phases, addEventListener and its options, the on<type> handlers
// (HTML §8.1.8) including the ones compiled from content attributes, and
// the Event interfaces a page constructs.

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::bindings {

namespace {

// HTML's GlobalEventHandlers (§8.1.8.2), with what the other specifications
// add to the set — the pointer, animation, transition, selection, scroll
// snap and content-visibility handlers — and the webkit-prefixed animation
// names every engine keeps for the pages that write them.
constexpr std::string_view global_event_handler_names[] = { "abort", "animationcancel", "animationend", "animationiteration",
    "animationstart", "auxclick", "beforeinput", "beforematch", "beforetoggle", "beforexrselect", "blur", "cancel", "canplay",
    "canplaythrough", "change", "click", "close", "command", "contentvisibilityautostatechange", "contextlost", "contextmenu",
    "contextrestored", "copy", "cuechange", "cut", "dblclick", "drag", "dragend", "dragenter", "dragleave", "dragover", "dragstart",
    "drop", "durationchange", "emptied", "ended", "error", "focus", "formdata", "gotpointercapture", "input", "invalid", "keydown",
    "keypress", "keyup", "load", "loadeddata", "loadedmetadata", "loadstart", "lostpointercapture", "mousedown", "mouseenter",
    "mouseleave", "mousemove", "mouseout", "mouseover", "mouseup", "mousewheel", "paste", "pause", "play", "playing", "pointercancel",
    "pointerdown", "pointerenter", "pointerleave", "pointermove", "pointerout", "pointerover", "pointerrawupdate", "pointerup",
    "progress", "ratechange", "reset", "resize", "scroll", "scrollend", "scrollsnapchange", "scrollsnapchanging",
    "securitypolicyviolation", "seeked", "seeking", "select", "selectionchange", "selectstart", "slotchange", "stalled", "submit",
    "suspend", "timeupdate", "toggle", "transitioncancel", "transitionend", "transitionrun", "transitionstart", "volumechange",
    "waiting", "webkitanimationend", "webkitanimationiteration", "webkitanimationstart", "webkittransitionend", "wheel" };

// HTML's WindowEventHandlers (§8.1.8.2): the window's own set, which the
// body and frameset elements forward to it.
constexpr std::string_view window_event_handler_names[] = { "afterprint", "beforeprint", "beforeunload", "hashchange",
    "languagechange", "message", "messageerror", "offline", "online", "pagehide", "pagereveal", "pageshow", "pageswap", "popstate",
    "rejectionhandled", "storage", "unhandledrejection", "unload" };

// The six GlobalEventHandlers a body's attribute gives the window as well.
constexpr std::string_view body_window_handler_names[] = { "blur", "error", "focus", "load", "resize", "scroll" };

// Event types whose body attribute handler belongs to the window (HTML
// §8.1.8.2).
bool is_window_event_type(std::string_view type)
{
    for (std::string_view const candidate : window_event_handler_names) {
        if (candidate == type)
            return true;
    }
    for (std::string_view const candidate : body_window_handler_names) {
        if (candidate == type)
            return true;
    }
    return false;
}

} // namespace

std::span<std::string_view const> global_event_handler_types() { return global_event_handler_names; }
std::span<std::string_view const> window_event_handler_types() { return window_event_handler_names; }

namespace {

std::optional<EventObject*> this_event(js::Interpreter& interpreter, js::Value const& this_value)
{
    if (this_value.is_object()) {
        // A view another script world was handed stands for the event itself.
        if (auto* event = dynamic_cast<EventObject*>(this_value.as_object()))
            return event->original ? event->original : event;
    }
    return interpreter.throw_type_error("Illegal invocation");
}

// The element behind an event target, when it is one.
dom::Element* element_of(Realm::Internals& in, js::Object* target)
{
    NodeWrapper* wrapper = in.wrapper_of(js::Value::object(target));
    if (!wrapper || !wrapper->node().is_element())
        return nullptr;
    return static_cast<dom::Element*>(&wrapper->node());
}

// The on<type> handler of a target, the content attribute compiled when
// it is the current one (§8.1.8.1 "getting the current value of the event
// handler"). Null when there is none.
js::Value handler_value(Realm::Internals& in, js::Object* target, std::string_view type)
{
    HandlerMap* map = in.handlers_of(target);
    if (!map)
        return js::Value::null();
    std::string const key(type);
    // An attribute's text is the page's handler, whoever wrote it there: no
    // other script world compiles it, sees it or runs it a second time.
    if (&in.main_world() != &in) {
        auto const own = map->find(key);
        return own != map->end() && !own->second.from_attribute && js::Interpreter::is_callable(own->second.function) ? own->second.function : js::Value::null();
    }
    dom::Element* element = element_of(in, target);
    bool from_body = false;
    if (!element && in.is_window(target) && is_window_event_type(type)) {
        // The body's onload="…" is the window's handler.
        for (dom::Node* child : in.document->children()) {
            if (!child->is_element())
                continue;
            for (dom::Node* grandchild : child->children()) {
                if (grandchild->is_element() && static_cast<dom::Element*>(grandchild)->is_html("body")) {
                    element = static_cast<dom::Element*>(grandchild);
                    from_body = true;
                }
            }
        }
    }
    // A document with no window — one a parser or createHTMLDocument made,
    // one a frame has gone on from — has scripting disabled (HTML §8.1.3.4):
    // a handler attribute of its elements is never compiled, let alone run.
    if (element && !from_body) {
        NodeWrapper const* const wrapper = in.wrapper_of(js::Value::object(target));
        if (wrapper != nullptr && wrapper->realm().internals().document != &element->document())
            element = nullptr;
    }
    // Compiles an attribute's text into the map's entry for this type
    // (§8.1.8.1 "getting the current value of the event handler"). A
    // handler the page's policy refuses, or that does not compile, is
    // remembered with a null function: asked once, not at every dispatch.
    auto const compile = [&](std::string const& source, bool for_window, bool another_body) {
        EventHandler handler;
        handler.from_attribute = true;
        handler.source = source;
        handler.from_another_body = another_body;
        handler.function = js::Value::null();
        if (in.scripts_sandboxed() || in.inline_refused(net::InlineKind::ScriptAttribute, {}, source)) {
            ++in.stats.scripts_refused;
        } else {
            // Its names are looked up in the page's own globals, whichever
            // script world the event was sent from.
            js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
            std::u16string const body = js::utf16_from_utf8(source);
            // The window's onerror, which the body's attribute is, takes
            // the error's five parts by name (HTML §8.1.8.1).
            bool const window_onerror = for_window && key == "error";
            std::optional<js::Value> compiled
                = in.interpreter.compile_function(window_onerror ? u"event, source, lineno, colno, error" : u"event", body);
            if (compiled) {
                handler.function = *compiled;
            } else {
                js::Value const thrown = in.interpreter.take_exception();
                in.report_uncaught(thrown, for_window ? "<body on" + key + ">" : "on" + key + " attribute");
            }
        }
        (*map)[key] = handler;
    };
    if (element) {
        dom::Attr const* attribute = element->find_attribute("on" + key);
        auto it = map->find(key);
        if (attribute) {
            // The attribute's text, compiled when it is new, changed, or
            // stored raw by window_handler_attribute_written.
            if (it == map->end()
                || (it->second.from_attribute && (it->second.source != attribute->value || it->second.function.is_undefined())))
                compile(attribute->value, from_body, false);
        } else if (it != map->end() && it->second.from_attribute && !it->second.from_another_body) {
            map->erase(it);
        }
    }
    if (auto const raw = map->find(key);
        raw != map->end() && raw->second.from_attribute && raw->second.from_another_body && raw->second.function.is_undefined()) {
        // The attribute of a body other than the document's, stored raw as
        // it was set: the window's handler all the same (§8.1.8.2).
        std::string const source = raw->second.source;
        compile(source, true, true);
    }
    auto const it = map->find(key);
    if (it == map->end() || !js::Interpreter::is_callable(it->second.function))
        return js::Value::null();
    return it->second.function;
}


// Calls the target's handler for the event, if it has one; a `false`
// return cancels the event (§8.1.8.1 step 5, except for error events).
void call_handler(Realm::Internals& in, js::Object* target, EventObject& event)
{
    // SVG Animations §2.14: an animation element's onbegin, onend and
    // onrepeat are the handlers of beginEvent, endEvent and repeatEvent,
    // and of no event named begin, end or repeat.
    std::string_view type = event.type;
    if (type == "beginEvent" || type == "endEvent" || type == "repeatEvent" || type == "begin" || type == "end" || type == "repeat") {
        dom::Element const* const element = element_of(in, target);
        if (element && svg::SmilTimeline::is_animation_element(*element)) {
            if (!type.ends_with("Event"))
                return;
            type.remove_suffix(5);
        }
    }
    js::Value const handler = handler_value(in, target, type);
    if (!handler.is_object())
        return;
    js::Interpreter& interpreter = in.interpreter;
    js::Interpreter::Roots const roots(interpreter);
    interpreter.root(handler);
    js::Value const event_value = js::Value::object(in.event_view(event));
    // An ErrorEvent named error at a window or a worker's scope: the handler
    // is OnErrorEventHandler, called with the event's five parts, and true
    // from it is what cancels (HTML §8.1.8.1, special error event handling).
    bool const special = event.is_error_event && event.type == "error" && in.is_window(target);
    std::vector<js::Value> arguments { event_value };
    if (special) {
        arguments = { interpreter.root(in.string(event.message)), interpreter.root(in.string(event.filename)),
            js::Value::number(event.lineno), js::Value::number(event.colno), event.detail_value };
    }
    Realm::Internals::Entry const entry(in);
    in.enter_callback(handler);
    js::Outcome const outcome = interpreter.call_outcome(handler, js::Value::object(target), arguments);
    if (!outcome.ok) {
        if (!interpreter.terminated())
            in.report_uncaught(outcome.value, "on" + event.type + " handler");
        return;
    }
    if (special) {
        if (outcome.value.is_boolean() && outcome.value.as_boolean())
            event.default_prevented = true;
        return;
    }
    // onbeforeunload is OnBeforeUnloadEventHandler: anything it returns but
    // null and undefined cancels, and is what returnValue says if nothing
    // has said it (HTML §8.1.8.1).
    if (event.type == "beforeunload" && event.interface_name == "BeforeUnloadEvent") {
        if (outcome.value.is_undefined() || outcome.value.is_null())
            return;
        event.default_prevented = true;
        interpreter.root(outcome.value);
        std::optional<std::string> const text = in.to_utf8(outcome.value);
        if (text && event.members.empty())
            event.members.push_back(in.string(*text));
        else if (text && event.members[0].is_string() && event.members[0].as_string()->length() == 0)
            event.members[0] = in.string(*text);
        return;
    }
    if (event.type != "error" && event.type != "beforeunload" && outcome.value.is_boolean() && !outcome.value.as_boolean() && event.cancelable)
        event.default_prevented = true;
}

// Invokes the listeners of one target for the phase (§2.9.5 "inner invoke").
// What a wheel or touch listener stands over: the whole page when it is on
// the window, the document, its root or its body — where a listener is
// passive unless it says otherwise (DOM §2.7, "default passive value") —
// else the element; null for another target.
struct WheelListenerTarget {
    bool page = false;
    dom::Element* element = nullptr;
};

WheelListenerTarget wheel_listener_target(Realm::Internals& in, js::Object* object)
{
    if (object == in.interpreter.global_this() || as_window_proxy(js::Value::object(object)))
        return { true, nullptr };
    auto* const wrapper = dynamic_cast<NodeWrapper*>(object);
    if (!wrapper)
        return {};
    dom::Node& node = wrapper->node();
    if (node.type() == dom::NodeType::Document)
        return { true, nullptr };
    if (!node.is_element())
        return {};
    auto& element = static_cast<dom::Element&>(node);
    dom::Node* const parent = element.parent();
    if ((parent && parent->type() == dom::NodeType::Document) || &element == body_element(element.document()))
        return { true, &element };
    return { false, &element };
}

bool scroll_blocking_type(std::string_view type)
{
    return type == "wheel" || type == "mousewheel" || type == "touchstart" || type == "touchmove";
}

// A listener that may cancel a wheel: where it stands, the window cannot
// scroll the page ahead of it (Realm::wheel_listening_elements).
void note_wheel_listener(Realm::Internals& in, js::Object* object, std::string_view type, bool passive, int change)
{
    if (passive || (type != "wheel" && type != "mousewheel"))
        return;
    WheelListenerTarget const target = wheel_listener_target(in, object);
    if (target.page) {
        in.wheel_listening_everywhere += change;
    } else if (target.element) {
        if (change > 0) {
            in.wheel_listening.push_back(target.element);
        } else if (auto const it = std::find(in.wheel_listening.begin(), in.wheel_listening.end(), target.element);
                   it != in.wheel_listening.end()) {
            in.wheel_listening.erase(it);
        }
    }
}

// One listener of the target's, by its id: run unless it has been removed
// since the event reached the target.
void call_listener(Realm::Internals& in, js::Object* target, EventObject& event, std::uint64_t id)
{
    std::vector<ListenerEntry>* const list = in.listeners_of(target);
    if (list == nullptr)
        return;
    auto const it = std::find_if(list->begin(), list->end(),
        [id](ListenerEntry const& entry) { return entry.listener.id == id; });
    if (it == list->end())
        return;
    if (listener_aborted(it->listener)) {
        note_wheel_listener(in, target, it->type, it->listener.passive, -1);
        list->erase(it);
        return;
    }
    js::Interpreter::Roots const roots(in.interpreter);
    js::Value const callback = in.interpreter.root(it->listener.callback);
    bool const passive = it->listener.passive;
    if (it->listener.once) {
        note_wheel_listener(in, target, it->type, passive, -1);
        list->erase(it);
    }
    event.in_passive_listener = passive;
    js::Value const arguments[1] = { js::Value::object(in.event_view(event)) };
    // DOM §2.10 "inner invoke": a handleEvent that cannot be called is a
    // TypeError, reported like anything else a listener throws.
    if (js::Interpreter::is_callable(callback) && !callback.as_object()->is_proxy())
        in.call_reporting(callback, js::Value::object(target), arguments, event.type + " listener");
    else if (callback.is_object())
        in.call_interface_reporting(callback, "handleEvent", js::Value::object(target), arguments, event.type + " listener");
    event.in_passive_listener = false;
}

// The listener id after which the target's handler for the event runs: where
// its listener stands, after the listeners added before a script first set
// it (listener ids grow as they are added).
std::uint64_t handler_position(Realm::Internals& in, js::Object* target, EventObject const& event)
{
    if (HandlerMap* const handlers = in.handlers_of(target)) {
        if (auto const found = handlers->find(event.type); found != handlers->end())
            return found->second.position;
    }
    return 0;
}

void invoke(Realm::Internals& in, js::Object* target, EventObject& event, EventObject::Phase phase, bool capture)
{
    event.current_target = js::Value::object(target);
    event.phase = phase;
    // The list may change while listeners run: remember the ids and find
    // each again, skipping any that has been removed since. The ids are
    // taken before the handler runs, so a listener the handler adds waits
    // for the next event, as one added by a listener does (DOM §2.9, the
    // listeners are cloned before any is invoked).
    std::vector<std::uint64_t> ids;
    if (std::vector<ListenerEntry> const* const list = in.listeners_of(target)) {
        for (ListenerEntry const& entry : *list) {
            if (entry.type == event.type && entry.listener.capture == capture)
                ids.push_back(entry.listener.id);
        }
    }
    std::uint64_t const handler_at = capture ? 0 : handler_position(in, target, event);
    bool handler_done = capture;
    for (std::uint64_t const id : ids) {
        if (!handler_done && id > handler_at) {
            handler_done = true;
            call_handler(in, target, event);
        }
        if (event.stop_immediate)
            break;
        call_listener(in, target, event, id);
        if (in.interpreter.terminated())
            break;
    }
    if (!handler_done && !event.stop_immediate && !in.interpreter.terminated())
        call_handler(in, target, event);
}

// The same for a place several script worlds have listeners at, each on its
// own object for it: all of them in the order they were added, whichever
// world added them, as if they were one list. The objects are rooted by the
// caller.
void invoke_in_worlds(std::vector<std::pair<Realm::Internals*, js::Object*>> const& places, EventObject& event, EventObject::Phase phase, bool capture)
{
    struct Step {
        std::uint64_t at;
        bool handler;
        std::size_t place;
    };
    std::vector<Step> steps;
    for (std::size_t p = 0; p < places.size(); ++p) {
        auto const& [in, target] = places[p];
        if (std::vector<ListenerEntry> const* const list = in->listeners_of(target)) {
            for (ListenerEntry const& entry : *list) {
                if (entry.type == event.type && entry.listener.capture == capture)
                    steps.push_back({ entry.listener.id, false, p });
            }
        }
        if (!capture)
            steps.push_back({ handler_position(*in, target, event), true, p });
    }
    std::ranges::stable_sort(steps, [](Step const& a, Step const& b) { return a.at != b.at ? a.at < b.at : a.handler < b.handler; });
    event.phase = phase;
    for (Step const& step : steps) {
        auto const& [in, target] = places[step.place];
        if (event.stop_immediate || in->interpreter.terminated())
            return;
        event.current_target = js::Value::object(target);
        if (step.handler)
            call_handler(*in, target, event);
        else
            call_listener(*in, target, event, step.at);
    }
}

// The listener options: a boolean is `capture`; an object carries the
// three flags (§2.7).
struct ListenerOptions {
    bool capture = false;
    bool once = false;
    std::optional<bool> passive; // unset: the default passive value
    js::Value signal; // an AbortSignal, or undefined
};

std::optional<ListenerOptions> parse_options(js::Interpreter& interpreter, js::Value const& options, bool adding)
{
    ListenerOptions parsed;
    if (options.is_object()) {
        for (auto const& [name, flag] : { std::pair { "capture", &parsed.capture }, std::pair { "once", &parsed.once } }) {
            std::optional<js::Value> const value = interpreter.get(options, name);
            if (!value)
                return std::nullopt;
            *flag = js::Interpreter::to_boolean(*value);
        }
        std::optional<js::Value> const passive = interpreter.get(options, "passive");
        if (!passive)
            return std::nullopt;
        if (!passive->is_undefined())
            parsed.passive = js::Interpreter::to_boolean(*passive);
        std::optional<js::Value> const signal = adding ? interpreter.get(options, "signal") : js::Value::undefined();
        if (!signal)
            return std::nullopt;
        if (!signal->is_undefined()) {
            if (!signal->is_object() || dynamic_cast<AbortSignalObject*>(signal->as_object()) == nullptr) {
                (void)interpreter.throw_type_error("Failed to execute 'addEventListener' on 'EventTarget': member signal is not of type 'AbortSignal'.");
                return std::nullopt;
            }
            parsed.signal = *signal;
        }
    } else {
        parsed.capture = js::Interpreter::to_boolean(options);
    }
    return parsed;
}

// The EventTarget a method's `this` names (WebIDL §3.7.6), with the realm
// whose listeners are its: undefined or null is the realm's window, which a
// bare addEventListener(…) reaches; a WindowProxy is the window it stands
// for, which only a script of that window's origin may reach; any other
// object is itself, when it is an EventTarget at all.
struct ThisTarget {
    Realm::Internals* internals;
    js::Object* object;
};

std::optional<ThisTarget> event_target_of(js::Interpreter& interpreter, js::Value const& this_value)
{
    if (this_value.is_nullish())
        return ThisTarget { &internals_of(interpreter), interpreter.global_this() };
    if (WindowProxyObject* const proxy = as_window_proxy(this_value)) {
        if (!is_platform_object_same_origin(interpreter, proxy->record())) {
            throw_security_error(interpreter);
            return std::nullopt;
        }
        return ThisTarget { &proxy->internals(), proxy };
    }
    if (!this_value.is_object() || !internals_of(interpreter).listeners_of(this_value.as_object())) {
        interpreter.throw_type_error("Illegal invocation");
        return std::nullopt;
    }
    return ThisTarget { &internals_of(interpreter), this_value.as_object() };
}

Native add_event_listener(js::Interpreter& interpreter, js::Value const& this_value, Args args)
{
    std::optional<ThisTarget> const target = event_target_of(interpreter, this_value);
    if (!target)
        return std::nullopt;
    Realm::Internals& in = *target->internals;
    std::vector<ListenerEntry>* list = in.listeners_of(target->object);
    if (!list)
        return interpreter.throw_type_error("Illegal invocation");
    std::optional<std::string> const type = in.to_utf8(js::argument(args, 0));
    if (!type)
        return std::nullopt;
    js::Value const callback = js::argument(args, 1);
    std::optional<ListenerOptions> const options = parse_options(interpreter, js::argument(args, 2), true);
    if (!options)
        return std::nullopt;
    if (!callback.is_object())
        return js::Value::undefined(); // null is allowed and does nothing
    if (options->signal.is_object() && static_cast<AbortSignalObject*>(options->signal.as_object())->aborted)
        return js::Value::undefined();
    // Those whose signals have aborted since are gone.
    list = in.listeners_of(target->object);
    std::erase_if(*list, [&](ListenerEntry const& entry) {
        if (!listener_aborted(entry.listener))
            return false;
        note_wheel_listener(in, target->object, entry.type, entry.listener.passive, -1);
        return true;
    });
    for (ListenerEntry const& entry : *list) {
        if (entry.type == *type && entry.listener.callback == callback && entry.listener.capture == options->capture)
            return js::Value::undefined(); // already registered
    }
    Listener listener;
    listener.callback = callback;
    listener.id = in.main_world().next_listener_id++;
    listener.capture = options->capture;
    listener.once = options->once;
    listener.signal = options->signal;
    listener.passive = options->passive.value_or(scroll_blocking_type(*type) && wheel_listener_target(in, target->object).page);
    note_wheel_listener(in, target->object, *type, listener.passive, 1);
    list->push_back(ListenerEntry { *type, listener });
    return js::Value::undefined();
}

Native remove_event_listener(js::Interpreter& interpreter, js::Value const& this_value, Args args)
{
    std::optional<ThisTarget> const target = event_target_of(interpreter, this_value);
    if (!target)
        return std::nullopt;
    Realm::Internals& in = *target->internals;
    std::vector<ListenerEntry>* list = in.listeners_of(target->object);
    if (!list)
        return interpreter.throw_type_error("Illegal invocation");
    std::optional<std::string> const type = in.to_utf8(js::argument(args, 0));
    if (!type)
        return std::nullopt;
    js::Value const callback = js::argument(args, 1);
    std::optional<ListenerOptions> const options = parse_options(interpreter, js::argument(args, 2), false);
    if (!options)
        return std::nullopt;
    auto const it = std::find_if(list->begin(), list->end(), [&](ListenerEntry const& entry) {
        return entry.type == *type && entry.listener.callback == callback && entry.listener.capture == options->capture;
    });
    if (it != list->end()) {
        note_wheel_listener(in, target->object, *type, it->listener.passive, -1);
        list->erase(it);
    }
    return js::Value::undefined();
}

Native dispatch_event_native(js::Interpreter& interpreter, js::Value const& this_value, Args args)
{
    std::optional<ThisTarget> const target = event_target_of(interpreter, this_value);
    if (!target)
        return std::nullopt;
    js::Value const event_value = js::argument(args, 0);
    EventObject* event = event_value.is_object() ? dynamic_cast<EventObject*>(event_value.as_object()) : nullptr;
    if (!event)
        return interpreter.throw_type_error("parameter 1 is not of type 'Event'");
    if (event->original)
        event = event->original;
    if (event->dispatching || !event->initialized)
        return internals_of(interpreter).throw_dom_exception("InvalidStateError", "The event is already being dispatched");
    event->is_trusted = false;
    Realm::Internals& in = *target->internals;
    // A click a script dispatches at an element sets off what a click does
    // (DOM §2.9: a MouseEvent named click is an activation event).
    if (event->type == "click") {
        dom::Node* const node = in.realm.node_of(js::Value::object(target->object));
        js::Object const* const mouse = in.prototype("MouseEvent");
        bool is_mouse = false;
        for (js::Object const* proto = event->prototype(); proto != nullptr && !is_mouse; proto = proto->prototype())
            is_mouse = proto == mouse;
        if (node != nullptr && node->is_element() && is_mouse) {
            js::Interpreter::Roots const roots(interpreter);
            interpreter.root(event_value);
            return js::Value::boolean(
                dispatch_with_activation(in, static_cast<dom::Element&>(*node), event->bubbles, [&] { return in.dispatch(*event, target->object); }));
        }
    }
    return js::Value::boolean(in.dispatch(*event, target->object));
}

// Reads the common members of an EventInit dictionary.
std::optional<bool> init_flag(js::Interpreter& interpreter, js::Value const& init, std::string_view name, bool fallback)
{
    if (!init.is_object())
        return fallback;
    std::optional<js::Value> const value = interpreter.get(init, name);
    if (!value)
        return std::nullopt;
    return value->is_undefined() ? fallback : js::Interpreter::to_boolean(*value);
}

std::optional<double> init_number(js::Interpreter& interpreter, js::Value const& init, std::string_view name, double fallback)
{
    if (!init.is_object())
        return fallback;
    std::optional<js::Value> const value = interpreter.get(init, name);
    if (!value)
        return std::nullopt;
    if (value->is_undefined())
        return fallback;
    return interpreter.to_number(*value);
}

std::optional<std::string> init_string(js::Interpreter& interpreter, js::Value const& init, std::string_view name)
{
    if (!init.is_object())
        return std::string();
    std::optional<js::Value> const value = interpreter.get(init, name);
    if (!value)
        return std::nullopt;
    if (value->is_undefined())
        return std::string();
    return internals_of(interpreter).to_utf8(*value);
}

std::optional<js::Value> init_value(js::Interpreter& interpreter, js::Value const& init, std::string_view name)
{
    if (!init.is_object())
        return js::Value::null();
    std::optional<js::Value> const value = interpreter.get(init, name);
    if (!value)
        return std::nullopt;
    return value->is_undefined() ? js::Value::null() : *value;
}

// --- The events declared by their members -----------------------------------------------

// Event interfaces whose members are values of their own, read from the
// init dictionary into EventObject::members in this order — each list is
// the dictionary's, sorted as WebIDL reads a dictionary's members — and
// answered by one getter that knows its slot. An event the engine makes
// itself without setting them answers each member's default.
enum class TableKind : std::uint8_t {
    String,
    NullableString, // DOMString?, null by default
    Boolean,
    Number,
    NullableObject, // an object or null
    RequiredObject, // a required member: a TypeError when absent
    TouchList, // sequence<Touch>, answered as a TouchList
};
struct TableMember {
    std::string_view name;
    TableKind kind;
};
struct TableEvent {
    std::string_view name;
    std::string_view parent;
    std::span<TableMember const> members;
    bool constructible = true;
    // Installed with the realm rather than with the rest: pageshow, fired
    // at every load, is one.
    bool eager = false;
};

constexpr TableMember page_transition_members[] = { { "persisted", TableKind::Boolean } };
constexpr TableMember hash_change_members[] = { { "oldURL", TableKind::String }, { "newURL", TableKind::String } };
constexpr TableMember storage_members[] = { { "key", TableKind::NullableString }, { "newValue", TableKind::NullableString },
    { "oldValue", TableKind::NullableString }, { "storageArea", TableKind::NullableObject }, { "url", TableKind::String } };
constexpr TableMember before_unload_members[] = { { "returnValue", TableKind::String } };
constexpr TableMember composition_members[] = { { "data", TableKind::String } };
constexpr TableMember drag_members[] = { { "dataTransfer", TableKind::NullableObject } };
constexpr TableMember clipboard_members[] = { { "clipboardData", TableKind::NullableObject } };
constexpr TableMember media_query_members[] = { { "matches", TableKind::Boolean }, { "media", TableKind::String } };
constexpr TableMember form_data_members[] = { { "formData", TableKind::RequiredObject } };
constexpr TableMember command_members[] = { { "command", TableKind::String }, { "source", TableKind::NullableObject } };
constexpr TableMember touch_event_members[] = { { "changedTouches", TableKind::TouchList }, { "targetTouches", TableKind::TouchList },
    { "touches", TableKind::TouchList } };

constexpr TableEvent table_events[] = {
    { "PageTransitionEvent", "Event", page_transition_members, true, true },
    { "HashChangeEvent", "Event", hash_change_members, true, true },
    { "StorageEvent", "Event", storage_members },
    { "BeforeUnloadEvent", "Event", before_unload_members, false },
    { "CompositionEvent", "UIEvent", composition_members },
    { "DragEvent", "MouseEvent", drag_members },
    { "ClipboardEvent", "Event", clipboard_members },
    { "MediaQueryListEvent", "Event", media_query_members },
    { "FormDataEvent", "Event", form_data_members },
    { "CommandEvent", "Event", command_members },
    { "TouchEvent", "UIEvent", touch_event_members },
};

TableEvent const* table_event(std::string_view name)
{
    for (TableEvent const& entry : table_events) {
        if (entry.name == name)
            return &entry;
    }
    return nullptr;
}

js::Value member_default(Realm::Internals& in, TableKind kind)
{
    switch (kind) {
    case TableKind::String:
        return in.string("");
    case TableKind::Boolean:
        return js::Value::boolean(false);
    case TableKind::Number:
        return js::Value::number(0);
    case TableKind::TouchList: {
        js::Value const list = js::Value::object(in.interpreter.new_array());
        list.as_object()->set_prototype(in.prototype("TouchList"));
        return list;
    }
    case TableKind::NullableString:
    case TableKind::NullableObject:
    case TableKind::RequiredObject:
        break;
    }
    return js::Value::null();
}

// Reads the table's members of `interface` out of the init dictionary.
bool read_table_members(js::Interpreter& interpreter, std::string_view interface, js::Value const& init, EventObject& event)
{
    TableEvent const* const entry = table_event(interface);
    if (entry == nullptr)
        return true;
    Realm::Internals& in = internals_of(interpreter);
    for (TableMember const& member : entry->members) {
        std::optional<js::Value> given = init.is_object() ? interpreter.get(init, member.name) : js::Value::undefined();
        if (!given)
            return false;
        js::Value value;
        switch (member.kind) {
        case TableKind::String:
        case TableKind::NullableString: {
            if (given->is_undefined() || (member.kind == TableKind::NullableString && given->is_null())) {
                value = member_default(in, member.kind);
                break;
            }
            std::optional<std::string> const text = in.to_utf8(*given);
            if (!text)
                return false;
            value = in.string(*text);
            break;
        }
        case TableKind::Boolean:
            value = js::Value::boolean(!given->is_undefined() && js::Interpreter::to_boolean(*given));
            break;
        case TableKind::Number: {
            std::optional<double> const number = given->is_undefined() ? 0.0 : interpreter.to_number(*given);
            if (!number)
                return false;
            value = js::Value::number(*number);
            break;
        }
        case TableKind::NullableObject:
            value = given->is_nullish() ? js::Value::null() : *given;
            break;
        case TableKind::RequiredObject:
            if (given->is_undefined()) {
                interpreter.throw_type_error("Failed to construct '" + std::string(interface) + "': required member " + std::string(member.name)
                    + " is undefined.");
                return false;
            }
            if (member.name == "formData" && !form_data_entries(*given)) {
                interpreter.throw_type_error("Failed to construct 'FormDataEvent': member formData is not of type 'FormData'.");
                return false;
            }
            value = *given;
            break;
        case TableKind::TouchList: {
            js::ArrayObject* const list = interpreter.new_array();
            list->set_prototype(in.prototype("TouchList"));
            value = js::Value::object(list);
            if (!given->is_undefined()) {
                if (!given->is_object()) {
                    interpreter.throw_type_error("Failed to construct '" + std::string(interface) + "': The provided value cannot be converted to a sequence.");
                    return false;
                }
                std::optional<js::Value> const length = interpreter.get(*given, "length");
                std::optional<double> const count = length ? interpreter.to_number(*length) : std::nullopt;
                if (!count)
                    return false;
                for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(std::max(0.0, *count)); ++i) {
                    std::optional<js::Value> const touch = interpreter.get(*given, js::PropertyKey::index(i));
                    if (!touch)
                        return false;
                    list->push(*touch);
                }
            }
            break;
        }
        }
        event.members.push_back(value);
    }
    return true;
}

// `new Event(type, init)` for every interface: the fields the dictionary
// names are read by the interface's constructor.
js::NativeFunction::ConstructCallback event_constructor(std::string interface)
{
    return [interface](js::Interpreter& interpreter, Args args, js::Object*) -> Native {
        Realm::Internals& in = internals_of(interpreter);
        if (args.empty())
            return interpreter.throw_type_error("Failed to construct '" + interface + "': 1 argument required");
        std::optional<std::string> const type = in.to_utf8(args[0]);
        if (!type)
            return std::nullopt;
        js::Value const given = js::argument(args, 1);
        js::Value const init = given.is_null() ? js::Value::undefined() : given;
        if (!init.is_undefined() && !init.is_object())
            return interpreter.throw_type_error("Failed to construct '" + interface + "': parameter 2 is not a dictionary");
        std::optional<bool> const bubbles = init_flag(interpreter, init, "bubbles", false);
        std::optional<bool> const cancelable = init_flag(interpreter, init, "cancelable", false);
        std::optional<bool> const composed = init_flag(interpreter, init, "composed", false);
        if (!bubbles || !cancelable || !composed)
            return std::nullopt;
        js::Interpreter::Roots const roots(interpreter);
        interpreter.root(init);
        EventObject* event = in.new_event(interface, *type, *bubbles, *cancelable);
        interpreter.root(js::Value::object(event));
        event->composed = *composed;
        if (interface == "CustomEvent") {
            std::optional<js::Value> const detail = init_value(interpreter, init, "detail");
            if (!detail)
                return std::nullopt;
            event->detail_value = *detail;
        }
        if (interface == "SubmitEvent") {
            std::optional<js::Value> const submitter = init_value(interpreter, init, "submitter");
            if (!submitter)
                return std::nullopt;
            dom::Node const* const node = internals_of(interpreter).realm.node_of(*submitter);
            if (!submitter->is_undefined() && !submitter->is_null()
                && !(node && node->is_element() && static_cast<dom::Element const*>(node)->is_html()))
                return interpreter.throw_type_error("Failed to construct 'SubmitEvent': the submitter is not of type 'HTMLElement'.");
            event->related_target = submitter->is_undefined() ? js::Value::null() : *submitter;
        }
        if (interface == "CloseEvent") {
            std::optional<bool> const clean = init_flag(interpreter, init, "wasClean", false);
            std::optional<double> const code = clean ? init_number(interpreter, init, "code", 0) : std::nullopt;
            std::optional<std::string> reason = code ? init_string(interpreter, init, "reason") : std::nullopt;
            if (!reason)
                return std::nullopt;
            event->was_clean = *clean;
            event->close_code = static_cast<std::uint16_t>(js::Interpreter::double_to_uint32(*code));
            event->message = std::move(*reason);
        }
        if (interface == "ProgressEvent") {
            std::optional<bool> const computable = init_flag(interpreter, init, "lengthComputable", false);
            std::optional<double> const loaded = init_number(interpreter, init, "loaded", 0);
            std::optional<double> const total = init_number(interpreter, init, "total", 0);
            if (!computable || !loaded || !total)
                return std::nullopt;
            event->length_computable = *computable;
            event->loaded = *loaded;
            event->total = *total;
        }
        if (interface == "ErrorEvent") {
            std::optional<std::string> message = init_string(interpreter, init, "message");
            std::optional<std::string> filename = init_string(interpreter, init, "filename");
            std::optional<double> const lineno = init_number(interpreter, init, "lineno", 0);
            std::optional<double> const colno = init_number(interpreter, init, "colno", 0);
            // The error is any value, undefined when the dictionary has none.
            std::optional<js::Value> const error = init.is_object() ? interpreter.get(init, "error") : js::Value::undefined();
            if (!message || !filename || !lineno || !colno || !error)
                return std::nullopt;
            event->message = std::move(*message);
            event->filename = std::move(*filename);
            event->lineno = to_unsigned_long(*lineno);
            event->colno = to_unsigned_long(*colno);
            event->detail_value = *error;
        }
        if (interface == "AnimationEvent" || interface == "TransitionEvent") {
            // The dictionary's members in their order: the name (or the
            // property), the seconds elapsed, the pseudo-element.
            std::optional<js::Value> const animation = init_value(interpreter, init, "animation");
            if (!animation)
                return std::nullopt;
            event->detail_value = *animation;
            std::optional<std::string> name;
            std::optional<double> elapsed;
            if (interface == "AnimationEvent") {
                if (!(name = init_string(interpreter, init, "animationName")))
                    return std::nullopt;
                if (!(elapsed = init_number(interpreter, init, "elapsedTime", 0)))
                    return std::nullopt;
            } else {
                if (!(elapsed = init_number(interpreter, init, "elapsedTime", 0)))
                    return std::nullopt;
                if (!(name = init_string(interpreter, init, "propertyName")))
                    return std::nullopt;
            }
            std::optional<std::string> pseudo = init_string(interpreter, init, "pseudoElement");
            if (!pseudo)
                return std::nullopt;
            event->animation_name = std::move(*name);
            event->elapsed_time = *elapsed;
            event->pseudo_element = std::move(*pseudo);
        }
        if (interface == "SnapEvent") {
            for (auto const& [name, slot] : { std::pair { "snapTargetBlock", &event->detail_value }, std::pair { "snapTargetInline", &event->source_value } }) {
                std::optional<js::Value> const node = init_value(interpreter, init, name);
                if (!node)
                    return std::nullopt;
                *slot = node->is_undefined() ? js::Value::null() : *node;
            }
        }
        if (interface == "ToggleEvent") {
            std::optional<std::string> old_state = init_string(interpreter, init, "oldState");
            std::optional<std::string> new_state = init_string(interpreter, init, "newState");
            if (!old_state || !new_state)
                return std::nullopt;
            event->old_state = std::move(*old_state);
            event->new_state = std::move(*new_state);
            std::optional<js::Value> const source = init_value(interpreter, init, "source");
            if (!source)
                return std::nullopt;
            dom::Node const* const node = in.realm.node_of(*source);
            if (!source->is_nullish() && !(node && node->is_element()))
                return interpreter.throw_type_error("Failed to construct 'ToggleEvent': member source is not of type 'Element'.");
            event->source_value = source->is_undefined() ? js::Value::null() : *source;
        }
        if (interface == "MessageEvent") {
            std::optional<js::Value> const data = init_value(interpreter, init, "data");
            std::optional<std::string> origin = init_string(interpreter, init, "origin");
            std::optional<js::Value> const source = init_value(interpreter, init, "source");
            std::optional<js::Value> const ports = init_value(interpreter, init, "ports");
            if (!data || !origin || !source || !ports)
                return std::nullopt;
            event->detail_value = data->is_undefined() ? js::Value::null() : *data;
            event->origin = std::move(*origin);
            event->source_value = source->is_nullish() ? js::Value::null() : *source;
            event->ports = ports->is_nullish() ? js::Value::undefined() : *ports;
        }
        if (interface == "UIEvent" || interface == "MouseEvent" || interface == "KeyboardEvent" || interface == "InputEvent"
            || interface == "FocusEvent" || interface == "PointerEvent" || interface == "WheelEvent" || interface == "CompositionEvent"
            || interface == "DragEvent" || interface == "TouchEvent") {
            std::optional<double> const detail = init_number(interpreter, init, "detail", 0);
            if (!detail)
                return std::nullopt;
            event->detail = static_cast<int>(*detail);
        }
        if (interface == "MouseEvent" || interface == "PointerEvent" || interface == "WheelEvent" || interface == "KeyboardEvent"
            || interface == "DragEvent" || interface == "TouchEvent") {
            for (auto const& [name, flag] : { std::pair { "ctrlKey", &event->ctrl_key }, std::pair { "shiftKey", &event->shift_key },
                     std::pair { "altKey", &event->alt_key }, std::pair { "metaKey", &event->meta_key } }) {
                std::optional<bool> const value = init_flag(interpreter, init, name, false);
                if (!value)
                    return std::nullopt;
                *flag = *value;
            }
        }
        if (interface == "MouseEvent" || interface == "PointerEvent" || interface == "WheelEvent" || interface == "DragEvent") {
            for (auto const& [name, field] : { std::pair { "clientX", &event->client_x }, std::pair { "clientY", &event->client_y },
                     std::pair { "screenX", &event->screen_x }, std::pair { "screenY", &event->screen_y },
                     std::pair { "button", &event->button }, std::pair { "buttons", &event->buttons } }) {
                std::optional<double> const value = init_number(interpreter, init, name, 0);
                if (!value)
                    return std::nullopt;
                *field = static_cast<int>(*value);
            }
            std::optional<js::Value> const related = init_value(interpreter, init, "relatedTarget");
            if (!related)
                return std::nullopt;
            event->related_target = *related;
        }
        if (interface == "WheelEvent") {
            std::optional<double> const dx = init_number(interpreter, init, "deltaX", 0);
            std::optional<double> const dy = init_number(interpreter, init, "deltaY", 0);
            if (!dx || !dy)
                return std::nullopt;
            event->delta_x = *dx;
            event->delta_y = *dy;
        }
        if (interface == "KeyboardEvent") {
            std::optional<std::string> key = init_string(interpreter, init, "key");
            std::optional<std::string> code = init_string(interpreter, init, "code");
            std::optional<double> const key_code = init_number(interpreter, init, "keyCode", 0);
            std::optional<double> const location = init_number(interpreter, init, "location", 0);
            std::optional<bool> const repeat = init_flag(interpreter, init, "repeat", false);
            if (!key || !code || !key_code || !location || !repeat)
                return std::nullopt;
            event->key = std::move(*key);
            event->code = std::move(*code);
            event->key_code = static_cast<int>(*key_code);
            event->key_location = static_cast<int>(*location);
            event->repeat = *repeat;
        }
        if (interface == "InputEvent") {
            std::optional<std::string> data = init_string(interpreter, init, "data");
            std::optional<std::string> input_type = init_string(interpreter, init, "inputType");
            if (!data || !input_type)
                return std::nullopt;
            event->data = std::move(*data);
            event->input_type = std::move(*input_type);
            std::optional<js::Value> const composing = init_value(interpreter, init, "isComposing");
            if (!composing)
                return std::nullopt;
            event->is_composing = js::Interpreter::to_boolean(*composing);
            // targetRanges: kept as live ranges, so that they follow what
            // happens to the tree, as a dispatched edit's do; a range that
            // is not one of this tree throws now (IndexSizeError).
            std::optional<js::Value> const ranges = init_value(interpreter, init, "targetRanges");
            if (!ranges)
                return std::nullopt;
            if (ranges->is_object()) {
                Realm::Internals& internals = internals_of(interpreter);
                std::optional<js::Value> const length = interpreter.get(*ranges, "length");
                std::optional<double> const count = length ? interpreter.to_number(*length) : std::nullopt;
                if (!count)
                    return std::nullopt;
                js::ArrayObject* const kept = interpreter.new_array();
                event->target_ranges = js::Value::object(kept);
                event->target_ranges_given = true;
                for (int i = 0; i < static_cast<int>(*count); ++i) {
                    std::optional<js::Value> const range = interpreter.get(*ranges, std::to_string(i));
                    if (!range)
                        return std::nullopt;
                    std::optional<js::Value> const start = interpreter.get(*range, "startContainer");
                    std::optional<js::Value> const start_offset = start ? interpreter.get(*range, "startOffset") : std::nullopt;
                    std::optional<js::Value> const end = start_offset ? interpreter.get(*range, "endContainer") : std::nullopt;
                    std::optional<js::Value> const end_offset = end ? interpreter.get(*range, "endOffset") : std::nullopt;
                    std::optional<double> const from = end_offset ? interpreter.to_number(*start_offset) : std::nullopt;
                    std::optional<double> const to = from ? interpreter.to_number(*end_offset) : std::nullopt;
                    if (!to)
                        return std::nullopt;
                    dom::Node* const start_node = internals.realm.node_of(*start);
                    dom::Node* const end_node = internals.realm.node_of(*end);
                    if (!start_node || !end_node)
                        return interpreter.throw_type_error("Failed to construct 'InputEvent': a target range is not a range.");
                    if (*from < 0 || *to < 0 || *from > boundary_length(*start_node) || *to > boundary_length(*end_node))
                        return internals.throw_dom_exception("IndexSizeError", "A target range's offset is past the end of its node.");
                    kept->push(js::Value::object(make_live_range(internals, *start_node, static_cast<std::uint32_t>(*from), *end_node, static_cast<std::uint32_t>(*to))));
                }
            }
        }
        if (interface == "FocusEvent") {
            std::optional<js::Value> const related = init_value(interpreter, init, "relatedTarget");
            if (!related)
                return std::nullopt;
            event->related_target = *related;
        }
        if (interface == "PopStateEvent") {
            std::optional<js::Value> const state = init_value(interpreter, init, "state");
            if (!state)
                return std::nullopt;
            event->detail_value = *state;
            std::optional<js::Value> const shown = init_value(interpreter, init, "hasUAVisualTransition");
            if (!shown)
                return std::nullopt;
            event->members = { js::Value::boolean(interpreter.to_boolean(*shown)) };
        }
        if (!read_table_members(interpreter, interface, init, *event))
            return std::nullopt;
        return js::Value::object(event);
    };
}

// A read-only accessor over an EventObject field.
template<typename Read>
Native read_event(js::Interpreter& interpreter, js::Value const& this_value, Read const& read)
{
    std::optional<EventObject*> const event = this_event(interpreter, this_value);
    if (!event)
        return std::nullopt;
    Realm::Internals& in = internals_of(interpreter);
    js::Value const value = read(in, **event);
    // What the event holds of another script world's — its target, the
    // window, the data it carries — as this world's scripts may have it.
    if (!value.is_object() || in.main_world().worlds.empty())
        return value;
    return in.to_world_from(value, **event);
}

template<typename Read>
void event_getter(Realm::Internals& in, js::Object& prototype, std::string_view name, Read read)
{
    if constexpr (Stateless<Read>) {
        define_getter(in, prototype, name,
            [](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_event(interpreter, this_value, Read {}); });
    } else {
        define_getter(in, prototype, name,
            [read](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_event(interpreter, this_value, read); });
    }
}

// A pointer position relative to the target's box, for offsetX/offsetY; an
// event with no box to be relative to answers with its place on the page,
// pageX and pageY (CSSOM View §10.1).
std::pair<double, double> offset_in_target(Realm::Internals& in, EventObject const& event)
{
    std::pair<int, int> const scroll = in.hooks.scroll_position ? in.hooks.scroll_position(*in.document) : std::pair<int, int> { 0, 0 };
    std::pair<double, double> const on_page { event.client_x + scroll.first, event.client_y + scroll.second };
    dom::Element* element = event.target.is_object() ? element_of(in, event.target.as_object()) : nullptr;
    if (!element || !in.hooks.layout_box)
        return on_page;
    std::optional<LayoutBox> const box = in.hooks.layout_box(*element);
    if (!box)
        return on_page;
    return { on_page.first - static_cast<double>(box->x), on_page.second - static_cast<double>(box->y) };
}

} // namespace

// --- Internals ---------------------------------------------------------------------------------

EventObject* Realm::Internals::event_view(EventObject& given)
{
    EventObject& event = given.original ? *given.original : given;
    if (event.made_in == realm_record || event.made_in == nullptr || event.made_in->host_defined == nullptr)
        return &event;
    // Between the worlds of one document only: a frame's realm of the same
    // origin is handed the event itself, as ever.
    Internals& document_realm = main_world();
    if (document_realm.worlds.empty() || &static_cast<Realm*>(event.made_in->host_defined)->internals().main_world() != &document_realm)
        return &event;
    for (auto const& [view_realm, view] : event.views) {
        if (view_realm == realm_record)
            return view;
    }
    js::Object* proto = prototype(event.interface_name);
    if (!proto)
        proto = prototype("Event");
    js::Interpreter::Roots const roots(interpreter);
    interpreter.root(js::Value::object(&event));
    EventObject* const view = interpreter.heap().allocate<EventObject>(proto);
    view->original = &event;
    view->made_in = realm_record;
    view->interface_name = event.interface_name;
    event.views.emplace_back(realm_record, view);
    return view;
}

js::Value Realm::Internals::to_world(js::Value const& value)
{
    if (!value.is_object())
        return value;
    Internals& document_realm = main_world();
    if (document_realm.worlds.empty())
        return value;
    js::Object* const object = value.as_object();
    if (auto* const wrapper = dynamic_cast<NodeWrapper*>(object)) {
        if (wrapper->detached() || wrapper->home_realm() == realm_record || wrapper->home_realm()->host_defined == nullptr)
            return value;
        // Another world's wrapper of a node of this document: this world's.
        if (&wrapper->realm().internals().main_world() != &document_realm)
            return value;
        return js::Value::object(wrap(wrapper->node()));
    }
    if (auto* const event = dynamic_cast<EventObject*>(object))
        return js::Value::object(event_view(*event));
    // The document's window, as any of its worlds holds it: this world's own.
    if (&document_realm != this && document_realm.is_window(object))
        return js::Value::object(window_proxy());
    for (std::unique_ptr<Realm> const& world : document_realm.worlds) {
        if (&world->internals() != this && world->internals().is_window(object))
            return js::Value::object(window_proxy());
    }
    // Another document's window (a message's source): the one this world has
    // of that document.
    if (WindowProxyObject* const proxy = as_window_proxy(value); proxy != nullptr && proxy->record().host_defined != nullptr) {
        Internals& theirs = proxy->internals();
        if (&theirs.main_world() != &document_realm && theirs.world_name != world_name)
            return js::Value::object(theirs.in_world_of(*this).window_proxy());
    }
    return value;
}

js::Value Realm::Internals::to_world_from(js::Value const& value, EventObject& event)
{
    js::Value const seen = to_world(value);
    if (!seen.is_object() || seen.as_object() != value.as_object())
        return seen;
    // Still the other world's own object. What the event carries as its
    // data or detail is copied for this world, once, as a message between
    // two windows is; an object that cannot be copied is not handed over.
    EventObject* const view = event_view(event);
    if (view == &event)
        return value;
    if (!event.detail_value.is_object() || event.detail_value.as_object() != value.as_object())
        return value;
    if (!view->detail_copied) {
        view->detail_copied = true;
        view->copied_detail = js::Value::null();
        Realm* const maker = event.made_in ? static_cast<Realm*>(event.made_in->host_defined) : nullptr;
        if (maker != nullptr) {
            js::Interpreter::Roots const roots(interpreter);
            interpreter.root(value);
            std::shared_ptr<SerializedMessage const> const message = structured_serialize(maker->internals(), value, {});
            if (message) {
                if (std::optional<Deserialized> copy = structured_deserialize(*this, *message))
                    view->copied_detail = copy->value;
            }
            if (interpreter.has_exception())
                interpreter.clear_exception();
        }
    }
    return view->copied_detail;
}

EventObject* Realm::Internals::new_event(std::string_view interface, std::string_view type, bool bubbles, bool cancelable)
{
    js::Object* proto = prototype(interface);
    if (!proto)
        proto = prototype("Event");
    EventObject* event = interpreter.heap().allocate<EventObject>(proto);
    event->type = std::string(type);
    event->bubbles = bubbles;
    event->cancelable = cancelable;
    event->initialized = true;
    event->time_stamp = now() - time_origin;
    event->is_error_event = interface == "ErrorEvent";
    event->made_in = realm_record;
    event->interface_name = std::string(interface);
    return event;
}

std::vector<ListenerEntry>* Realm::Internals::listeners_of(js::Object* target)
{
    if (is_window(target))
        return &window_listeners;
    if (auto* event_target = dynamic_cast<EventTargetObject*>(target))
        return &event_target->listeners;
    return nullptr;
}

HandlerMap* Realm::Internals::handlers_of(js::Object* target)
{
    if (is_window(target))
        return &window_handlers;
    if (auto* event_target = dynamic_cast<EventTargetObject*>(target))
        return &event_target->handlers;
    return nullptr;
}

bool Realm::Internals::dispatch(EventObject& event, js::Object* target)
{
    // §2.9 "dispatch". The path runs from the target up — a node's parent,
    // the slot it is assigned to, a shadow root's host when the event is
    // composed — to the document and the window; every wrapper on it is
    // rooted while listeners run.
    js::Interpreter::Roots const roots(interpreter);
    interpreter.root(js::Value::object(&event));
    interpreter.root(js::Value::object(target));
    ++stats.events_dispatched;
    event.dispatching = true;
    js::Value const said_target = event.target_is_document ? interpreter.root(js::Value::object(wrap(*document))) : js::Value::object(target);
    event.target = said_target;
    event.stop_propagation = false;
    event.stop_immediate = false;

    auto const node_of = [this](js::Object* object) -> dom::Node* {
        NodeWrapper* const wrapper = object != nullptr ? wrapper_of(js::Value::object(object)) : nullptr;
        return wrapper != nullptr ? &wrapper->node() : nullptr;
    };
    // A SMIL animation may begin or end by this event.
    if (document->smil)
        smil_event_dispatched(*this, event, node_of(target));
    auto const in_shadow_tree = [](dom::Node const* node) { return node != nullptr && node->root().is_shadow_root(); };
    auto const holds = [](dom::Node const& ancestor, dom::Node const& node) {
        for (dom::Node const* at = &node; at != nullptr; at = at->parent_or_host()) {
            if (at == &ancestor)
                return true;
        }
        return false;
    };
    // §2.5 "retarget" A against B: A as B may see it — out of every shadow
    // tree B is not itself inside.
    auto const retarget = [&](js::Value const& a, dom::Node const* b) -> js::Value {
        dom::Node* node = a.is_object() ? node_of(a.as_object()) : nullptr;
        if (node == nullptr)
            return a;
        dom::Node* const given = node;
        for (;;) {
            dom::Node& root = node->root();
            if (!root.is_shadow_root() || (b != nullptr && holds(root, *b)))
                break;
            node = &static_cast<dom::ShadowRoot&>(root).host();
        }
        return node == given ? a : interpreter.root(js::Value::object(wrap(*node)));
    };

    std::vector<EventObject::PathEntry> path;
    auto const append = [&](js::Object* invocation_target, js::Object* shadow_adjusted_target, js::Value const& related, bool slot_in_closed_tree) {
        EventObject::PathEntry entry;
        entry.invocation_target = invocation_target;
        entry.shadow_adjusted_target = shadow_adjusted_target;
        entry.related_target = related;
        dom::Node* const node = node_of(invocation_target);
        entry.in_shadow_tree = in_shadow_tree(node);
        entry.root_of_closed_tree
            = node != nullptr && node->is_shadow_root() && static_cast<dom::ShadowRoot*>(node)->mode == dom::ShadowRoot::Mode::Closed;
        entry.slot_in_closed_tree = slot_in_closed_tree;
        path.push_back(entry);
    };

    js::Value const given_related = event.related_target;
    dom::Node* const target_node = node_of(target);
    js::Value related = retarget(given_related, target_node);
    bool clear_targets = false;
    // An event whose related target is its target, once retargeted, goes
    // nowhere: the pointer moved within one shadow tree, as its host sees it.
    bool const dispatched = !(related.is_object() && related.as_object() == target)
        || (given_related.is_object() && given_related.as_object() == target);
    if (dispatched) {
        append(target, target, related, false);
        if (target_node != nullptr) {
            // §2.9 "get the parent": a node's assigned slot or its parent,
            // a shadow root's host unless the event is not composed and
            // began in that root's tree, the document's window except for
            // load. Answered as the node, when it is one, and its object.
            dom::Node const* const first_root = &target_node->root();
            auto const parent_of = [&](dom::Node& node) -> std::pair<dom::Node*, js::Object*> {
                if (dom::Element* const slot = node.assigned_slot())
                    return { slot, wrap(*slot) };
                if (node.type() == dom::NodeType::Document)
                    return { nullptr, &node == document && event.type != "load" ? window_proxy() : nullptr };
                if (node.is_shadow_root()) {
                    if (!event.composed && &node == first_root)
                        return { nullptr, nullptr };
                    dom::Element& host = static_cast<dom::ShadowRoot&>(node).host();
                    return { &host, wrap(host) };
                }
                dom::Node* const parent = node.parent();
                return { parent, parent != nullptr ? wrap(*parent) : nullptr };
            };
            dom::Node* adjusted = target_node;
            dom::Node* slottable = target_node->assigned_slot() != nullptr ? target_node : nullptr;
            bool slot_in_closed_tree = false;
            std::pair<dom::Node*, js::Object*> parent = parent_of(*target_node);
            while (parent.second != nullptr) {
                interpreter.root(js::Value::object(parent.second));
                if (slottable != nullptr) {
                    slottable = nullptr;
                    if (parent.first != nullptr) {
                        dom::Node const& root = parent.first->root();
                        slot_in_closed_tree = root.is_shadow_root() && static_cast<dom::ShadowRoot const&>(root).mode == dom::ShadowRoot::Mode::Closed;
                    }
                }
                if (parent.first != nullptr && parent.first->assigned_slot() != nullptr)
                    slottable = parent.first;
                related = retarget(given_related, parent.first);
                if (parent.first == nullptr || holds(adjusted->root(), *parent.first)) {
                    append(parent.second, nullptr, related, slot_in_closed_tree);
                } else if (related.is_object() && related.as_object() == parent.second) {
                    break;
                } else {
                    adjusted = parent.first;
                    append(parent.second, parent.second, related, slot_in_closed_tree);
                }
                parent = parent.first != nullptr ? parent_of(*parent.first) : std::pair<dom::Node*, js::Object*> { nullptr, nullptr };
                slot_in_closed_tree = false;
            }
            for (std::size_t i = path.size(); i-- > 0;) {
                if (path[i].shadow_adjusted_target == nullptr)
                    continue;
                clear_targets = in_shadow_tree(node_of(path[i].shadow_adjusted_target))
                    || (path[i].related_target.is_object() && in_shadow_tree(node_of(path[i].related_target.as_object())));
                break;
            }
        } else if (auto* event_target = dynamic_cast<EventTargetObject*>(target)) {
            // A target that is no node names its parent itself.
            for (js::Object* parent = event_target->event_parent(); parent != nullptr && path.size() < 64;) {
                interpreter.root(js::Value::object(parent));
                append(parent, nullptr, related, false);
                auto* const next = dynamic_cast<EventTargetObject*>(parent);
                parent = next != nullptr ? next->event_parent() : nullptr;
            }
        }
    }
    event.path = path;
    js::Value const previous_event = current_event;
    // A listener at a place on the path sees the target and the related
    // target as that place may: the nearest shadow-adjusted target at or
    // below it. window.event is not told to a listener inside a shadow tree.
    auto const arrive = [&](std::size_t at) {
        for (std::size_t i = at + 1; i-- > 0;) {
            if (path[i].shadow_adjusted_target != nullptr) {
                event.target = event.target_is_document ? said_target : js::Value::object(path[i].shadow_adjusted_target);
                break;
            }
        }
        event.related_target = path[at].related_target;
        current_event = path[at].in_shadow_tree ? js::Value::undefined() : js::Value::object(&event);
    };
    // The listeners of the other script worlds over this document, for the
    // same place on the path, on their own wrapper of the node (or their own
    // window) and with their own view of the event. A world that never
    // reached the node has no listener on it.
    Internals& document_realm = main_world();
    bool const other_worlds = !document_realm.worlds.empty();
    auto const invoke_everywhere = [&](js::Object* place, EventObject::Phase phase, bool capture) {
        dom::Node* const node = other_worlds ? node_of(place) : nullptr;
        bool const window = other_worlds && node == nullptr && is_window(place);
        if (node == nullptr && !window) {
            invoke(*this, place, event, phase, capture);
            return;
        }
        js::Interpreter::Roots const inner(interpreter);
        std::vector<std::pair<Internals*, js::Object*>> places { { this, place } };
        auto const there = [&](Internals& other) {
            if (&other == this)
                return;
            js::Object* theirs = window ? other.window_proxy() : other.existing_wrapper(*node);
            // The page's handler written in the markup is heard though no
            // script of the page has reached the element.
            if (theirs == nullptr && &other == &document_realm && node->is_element()
                && static_cast<dom::Element const&>(*node).find_attribute("on" + event.type) != nullptr)
                theirs = other.wrap(*node);
            if (theirs == nullptr)
                return;
            interpreter.root(js::Value::object(theirs));
            places.emplace_back(&other, theirs);
        };
        there(document_realm);
        for (std::unique_ptr<Realm> const& world : document_realm.worlds)
            there(world->internals());
        invoke_in_worlds(places, event, phase, capture);
        event.current_target = js::Value::object(place);
    };
    for (std::size_t i = path.size(); i-- > 0 && !event.stop_propagation;) {
        arrive(i);
        invoke_everywhere(path[i].invocation_target,
            path[i].shadow_adjusted_target != nullptr ? EventObject::Phase::AtTarget : EventObject::Phase::Capturing, true);
    }
    for (std::size_t i = 0; i < path.size() && !event.stop_propagation; ++i) {
        bool const at_target = path[i].shadow_adjusted_target != nullptr;
        if (!at_target && !event.bubbles)
            continue;
        arrive(i);
        invoke_everywhere(path[i].invocation_target, at_target ? EventObject::Phase::AtTarget : EventObject::Phase::Bubbling, false);
    }
    current_event = previous_event;
    event.phase = EventObject::Phase::None;
    event.current_target = js::Value::null();
    event.path.clear();
    event.dispatching = false;
    event.stop_propagation = false;
    event.stop_immediate = false;
    // What began inside a shadow tree is not left on the event for whoever
    // holds it afterwards (§2.9 step 9, "clear targets").
    event.related_target = given_related;
    if (clear_targets) {
        event.target = js::Value::null();
        event.related_target = js::Value::null();
    }
    return !event.default_prevented;
}

// --- Handler accessors ---------------------------------------------------------------------

bool listener_aborted(Listener const& listener)
{
    return listener.signal.is_object() && static_cast<AbortSignalObject const*>(listener.signal.as_object())->aborted;
}

void details_open_written(Realm::Internals& in, dom::Element& element, bool was_open)
{
    bool const is_open = element.find_attribute("open") != nullptr;
    if (was_open == is_open)
        return; // the value changed; the state did not
    queue_toggle_event(in, element, was_open, is_open);
}

void queue_toggle_event(Realm::Internals& in, dom::Element& element, bool was_open, bool is_open, dom::Element const* source, bool of_dialog)
{
    js::Object* const wrapper = in.wrap(element);
    Realm::Internals::ToggleTask task { is_open ? "open" : "closed", nullptr };
    if (source != nullptr)
        task.source = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(in.wrap(const_cast<dom::Element&>(*source))));
    // A dialog's own opening and closing is not its popover's.
    auto& tasks = of_dialog ? in.dialog_toggle_tasks : in.toggle_tasks;
    if (auto const queued = tasks.find(wrapper); queued != tasks.end()) {
        queued->second = std::move(task);
        return;
    }
    tasks.emplace(wrapper, std::move(task));
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(wrapper));
    std::string const old_state = was_open ? "open" : "closed";
    in.post_task([&in, held, old_state, of_dialog] {
        js::Object* const target = held->value().as_object();
        auto& waiting = of_dialog ? in.dialog_toggle_tasks : in.toggle_tasks;
        auto const queued = waiting.find(target);
        if (queued == waiting.end())
            return;
        Realm::Internals::ToggleTask const now = std::move(queued->second);
        waiting.erase(queued);
        Realm::Internals::Entry const entry(in);
        js::Interpreter::Roots const roots(in.interpreter);
        EventObject* event = in.new_event("ToggleEvent", "toggle", false, false);
        in.interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        event->old_state = old_state;
        event->new_state = now.new_state;
        event->source_value = now.source ? now.source->value() : js::Value::null();
        in.dispatch(*event, target);
    });
}

bool notify_rejection(Realm::Internals& in, js::PromiseObject& promise, std::string_view type)
{
    js::Interpreter& interp = in.interpreter;
    Realm::Internals::Entry const entry(in);
    js::Interpreter::Roots const roots(interp);
    interp.root(js::Value::object(&promise));
    // unhandledrejection is cancelable — canceled, nothing is printed;
    // rejectionhandled is not (HTML §8.1.7.3).
    EventObject* event = in.new_event("PromiseRejectionEvent", type, false, type == "unhandledrejection");
    interp.root(js::Value::object(event));
    event->is_trusted = true;
    event->promise_value = js::Value::object(&promise);
    event->detail_value = promise.result();
    return !in.dispatch(*event, in.window_proxy());
}

js::Value event_handler_of(Realm::Internals& in, js::Object* target, std::string_view type)
{
    return handler_value(in, target, type);
}

// A body's or frameset's on<type> content attribute for a window event is
// the window's handler (HTML §8.1.8.2, "determining the target of an event
// handler"): set, it is stored raw in the window's map and compiled when
// first read; removed, it goes. (The document's own body is read lazily by
// handler_value as well, so a parser-set attribute needs no hook.)
void window_handler_attribute_written(Realm::Internals& in, dom::Element& element, std::string_view local_name)
{
    if (!local_name.starts_with("on") || &element.document() != in.document)
        return;
    if (!element.is_html("body") && !element.is_html("frameset"))
        return;
    std::string_view const type = local_name.substr(2);
    if (!is_window_event_type(type))
        return;
    std::string const key(type);
    if (dom::Attr const* const attribute = element.find_attribute(local_name)) {
        EventHandler handler;
        handler.from_attribute = true;
        handler.source = attribute->value;
        handler.from_another_body = body_element(*in.document) != &element;
        in.window_handlers[key] = handler;
    } else if (auto const it = in.window_handlers.find(key); it != in.window_handlers.end() && it->second.from_attribute) {
        in.window_handlers.erase(it);
    }
}

namespace {

// The event type an on<type> accessor serves: one getter and one setter are
// every handler property's, each called as the function made for its
// property, whose key says which.
std::string handler_type_called(js::Interpreter& interpreter)
{
    js::NativeFunction const* const accessor = interpreter.active_native();
    std::string const name = accessor != nullptr ? member_name(*accessor) : std::string();
    return name.size() > 2 ? name.substr(2) : std::string();
}

Native event_handler_getter(js::Interpreter& interpreter, js::Value const& this_value, Args)
{
    js::NativeFunction const* const accessor = interpreter.active_native();
    std::string const type = handler_type_called(interpreter);
    Realm::Internals& internals = internals_of(interpreter);
    if (!this_value.is_object() || !internals.handlers_of(this_value.as_object())) {
        bool const lenient = accessor != nullptr && accessor->spec() != nullptr && (accessor->spec()->flags & member_flag::lenient_this) != 0;
        return lenient ? Native(js::Value::undefined()) : interpreter.throw_type_error("Illegal invocation");
    }
    return handler_value(internals, this_value.as_object(), type);
}

Native event_handler_setter(js::Interpreter& interpreter, js::Value const& this_value, Args args)
{
    std::string const type = handler_type_called(interpreter);
    Realm::Internals& internals = internals_of(interpreter);
    if (!this_value.is_object())
        return interpreter.throw_type_error("Illegal invocation");
    HandlerMap* map = internals.handlers_of(this_value.as_object());
    if (!map)
        return interpreter.throw_type_error("Illegal invocation");
    js::Value const value = js::argument(args, 0);
    EventHandler handler;
    handler.from_attribute = false;
    if (value.is_object())
        handler.function = value; // a callable, or an object the spec keeps and never calls
    // A handler set where none was takes its place after the listeners
    // already there; one replaced keeps the place it had.
    if (handler.function.is_object()) {
        auto const was = map->find(type);
        bool const placed = was != map->end() && was->second.function.is_object() && !was->second.from_attribute;
        handler.position = placed ? was->second.position : internals.main_world().next_listener_id++;
    }
    (*map)[type] = handler;
    return js::Value::undefined();
}

}

void define_event_handlers(Realm::Internals& in, js::Object& target, std::span<std::string_view const> types)
{
    std::string name;
    for (std::string_view const type : types) {
        // onmouseenter and onmouseleave are [LegacyLenientThis] (HTML
        // §8.1.8.2.1), and Chromium treats onreadystatechange so too: read
        // on the wrong object they are undefined, written they do nothing.
        MemberKind const kind = type == "mouseenter" || type == "mouseleave" || type == "readystatechange" ? MemberKind::LenientThis : MemberKind::Plain;
        name.assign("on");
        name.append(type);
        define_plain_attribute(in.interpreter, target, name, event_handler_getter, event_handler_setter, kind);
    }
}

// --- The table's interfaces, Touch and DataTransfer ---------------------------------------

namespace {

// A table member's getter: the datum says which interface (high bits) and
// which slot.
Native table_member_get(js::Interpreter& interp, js::Value const& this_value, Args)
{
    std::optional<EventObject*> const event = this_event(interp, this_value);
    if (!event)
        return std::nullopt;
    js::NativeFunction const* const accessor = interp.active_native();
    std::uint32_t const datum = accessor != nullptr && accessor->spec() != nullptr ? accessor->spec()->datum : 0;
    TableEvent const& entry = table_events[datum >> 8];
    std::size_t const slot = datum & 0xFF;
    if (slot < (*event)->members.size())
        return (*event)->members[slot];
    return member_default(internals_of(interp), entry.members[slot].kind);
}

// BeforeUnloadEvent.returnValue, the one member a listener writes.
Native return_value_set(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    std::optional<EventObject*> const event = this_event(interp, this_value);
    if (!event)
        return std::nullopt;
    std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
    if (!text)
        return std::nullopt;
    if ((*event)->members.empty())
        (*event)->members.push_back(js::Value::undefined());
    (*event)->members[0] = internals_of(interp).string(*text);
    return js::Value::undefined();
}

// The table's constructors share one function, which knows its interface
// by its own name.
Native table_event_construct(js::Interpreter& interp, Args args, js::Object* new_target)
{
    js::NativeFunction const* const constructor = interp.active_native();
    std::string const name = constructor != nullptr ? member_name(*constructor) : std::string();
    return event_constructor(name)(interp, args, new_target);
}

// A Touch (Touch Events §4.1): one point of contact, as its TouchInit gave it.
class TouchObject final : public js::Object {
public:
    explicit TouchObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    js::Value target;
    std::array<double, 12> numbers {}; // touch_number_names, in order
    std::string touch_type = "direct";
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(target);
    }
};

constexpr std::string_view touch_number_names[] = { "identifier", "clientX", "clientY", "screenX", "screenY", "pageX", "pageY", "radiusX",
    "radiusY", "rotationAngle", "force", "altitudeAngle" };

Native touch_number_get(js::Interpreter& interp, js::Value const& this_value, Args)
{
    auto* const touch = this_value.is_object() ? dynamic_cast<TouchObject*>(this_value.as_object()) : nullptr;
    if (touch == nullptr)
        return interp.throw_type_error("Illegal invocation");
    js::NativeFunction const* const accessor = interp.active_native();
    std::uint32_t const datum = accessor != nullptr && accessor->spec() != nullptr ? accessor->spec()->datum : 0;
    return js::Value::number(touch->numbers[datum]);
}

Native construct_touch(js::Interpreter& interp, Args args, js::Object*)
{
    Realm::Internals& in = internals_of(interp);
    js::Value const init = js::argument(args, 0);
    if (!init.is_object())
        return interp.throw_type_error("Failed to construct 'Touch': 1 argument required, but only 0 present.");
    js::Interpreter::Roots const roots(interp);
    auto* const touch = interp.heap().allocate<TouchObject>(in.prototype("Touch"));
    interp.root(js::Value::object(touch));
    std::optional<js::Value> const identifier = interp.get(init, "identifier");
    std::optional<js::Value> const target = identifier ? interp.get(init, "target") : std::nullopt;
    if (!target)
        return std::nullopt;
    if (identifier->is_undefined() || target->is_undefined())
        return interp.throw_type_error("Failed to construct 'Touch': required member " + std::string(identifier->is_undefined() ? "identifier" : "target")
            + " is undefined.");
    touch->target = *target;
    for (std::size_t i = 0; i < std::size(touch_number_names); ++i) {
        std::optional<double> const number = init_number(interp, init, touch_number_names[i], 0);
        if (!number)
            return std::nullopt;
        touch->numbers[i] = *number;
    }
    std::optional<std::string> type = init_string(interp, init, "touchType");
    if (!type)
        return std::nullopt;
    if (!type->empty())
        touch->touch_type = std::move(*type);
    return js::Value::object(touch);
}

// A DataTransfer (HTML §6.11.3): what a drag or a clipboard event carries,
// and what a page builds itself to hand a file input its files. Its items
// are its strings (a format each) and then its files: those a drag from
// another program or a paste brought (`chosen`), then those the page added.
class DataTransferObject final : public js::Object {
public:
    explicit DataTransferObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    std::vector<std::pair<std::string, std::string>> data;
    // Its files as Files, once the page has asked for one: those of
    // `chosen` first, then those the page put in with items.add(file).
    // Until then `chosen` alone says what they are.
    std::vector<js::Object*> file_objects;
    bool files_made = false;
    // The items as the page has met them, by what each stands for ("s:" and
    // a format, "f:" and a file's place): the same object every time.
    std::vector<std::pair<std::string, js::Object*>> item_objects;
    // A paste's data is the clipboard's, read but never changed (HTML's
    // "protected" and "read-only" modes); a copy's is the page's to fill.
    bool read_only = false;
    // A drag's store between dragstart and drop (HTML §6.11.3 "protected
    // mode"): its formats are seen, its data is not.
    bool protected_mode = false;
    // A drag's: effectAllowed may be set in dragstart alone.
    bool in_drag = false;
    std::string drop_effect = "none";
    std::string effect_allowed = "none";
    js::Object* files = nullptr;
    js::Object* items = nullptr;
    // A drag's files from another program (or a paste's): named in types as
    // "Files", the Files themselves seen only when the store is readable.
    std::vector<dom::forms::ChosenFile> chosen;
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(files);
        tracer.visit(items);
        for (js::Object* const file : file_objects)
            tracer.visit(file);
        for (auto const& [key, item] : item_objects)
            tracer.visit(item);
    }
    std::size_t file_count() const { return files_made ? file_objects.size() : chosen.size(); }
    // Whether its data may be read (not while a drag moves: protected mode).
    bool readable() const { return !protected_mode; }
    // Whether its items may be added and taken away (HTML's read/write mode).
    bool writable() const { return !read_only && !protected_mode; }
};

// Its item list (HTML §6.11.3.2): live, indexed as an array is — the store's
// items, made again whenever the store changes — and the same object for as
// long as the DataTransfer lives.
class DataTransferItemListObject final : public js::ArrayObject {
public:
    DataTransferItemListObject(js::Object* prototype, DataTransferObject& the_owner)
        : ArrayObject(prototype)
        , owner(&the_owner)
    {
    }
    DataTransferObject* owner;
    void trace(js::Tracer& tracer) override
    {
        ArrayObject::trace(tracer);
        tracer.visit(owner);
    }
};

// One of its items (HTML §6.11.3.3): what it stands for, while it is there;
// once taken away it is "disabled" and reads as nothing.
class DataTransferItemObject final : public js::Object {
public:
    DataTransferItemObject(js::Object* prototype, DataTransferObject& the_owner, std::string the_key)
        : Object(prototype, Class::Host)
        , owner(&the_owner)
        , key(std::move(the_key))
    {
    }
    DataTransferObject* owner;
    std::string key;
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(owner);
    }
};

// A dropped file as the file and directory entries API has it
// (webkitGetAsEntry: FileSystemFileEntry), as Chrome and Firefox give it.
class FileEntryObject final : public js::Object {
public:
    explicit FileEntryObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    js::Object* file = nullptr;
    std::string name;
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(file);
    }
};

DataTransferObject* data_transfer_this(js::Interpreter& interp, js::Value const& this_value)
{
    auto* const transfer = this_value.is_object() ? dynamic_cast<DataTransferObject*>(this_value.as_object()) : nullptr;
    if (transfer == nullptr)
        interp.throw_type_error("Illegal invocation");
    return transfer;
}

// A format as the data store keys it: lowercased, "text" as text/plain and
// "url" as text/uri-list.
std::string data_format(std::string format)
{
    for (char& c : format)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    if (format == "text")
        return "text/plain";
    if (format == "url")
        return "text/uri-list";
    return format;
}

void set_data(DataTransferObject& transfer, std::string const& format, std::string data)
{
    for (auto& [kept, value] : transfer.data) {
        if (kept == format) {
            value = std::move(data);
            return;
        }
    }
    transfer.data.emplace_back(format, std::move(data));
}

js::Value empty_file_list(Realm::Internals& in)
{
    js::Value const list = js::Value::object(in.interpreter.new_array());
    list.as_object()->set_prototype(in.prototype("FileList"));
    return list;
}

// The store's files made Files, once.
void make_files(Realm::Internals& in, DataTransferObject& transfer)
{
    if (transfer.files_made)
        return;
    js::Interpreter::Roots const roots(in.interpreter);
    for (dom::forms::ChosenFile const& file : transfer.chosen) {
        js::Object* const made = file_object_for(in, file);
        in.interpreter.root(js::Value::object(made));
        transfer.file_objects.push_back(made);
    }
    transfer.files_made = true;
}

std::string file_item_key(js::Object const* file)
{
    return "f:" + std::to_string(reinterpret_cast<std::uintptr_t>(file));
}

// The lists the page holds, made again from the store: its FileList (when
// made) and its item list (when made), each the same object as before.
// An item whose entry is gone is disabled and forgotten.
void refresh_transfer(Realm::Internals& in, DataTransferObject& transfer)
{
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    if (transfer.files) {
        auto* const list = static_cast<js::ArrayObject*>(transfer.files);
        list->set_length(0);
        make_files(in, transfer);
        for (js::Object* const file : transfer.file_objects)
            list->push(js::Value::object(file));
    }
    std::vector<std::string> keys;
    for (auto const& [format, value] : transfer.data)
        keys.push_back("s:" + format);
    if (transfer.items || !transfer.item_objects.empty())
        make_files(in, transfer);
    for (js::Object* const file : transfer.file_objects)
        keys.push_back(file_item_key(file));
    std::erase_if(transfer.item_objects, [&keys](auto& entry) {
        if (std::find(keys.begin(), keys.end(), entry.first) != keys.end())
            return false;
        static_cast<DataTransferItemObject*>(entry.second)->key.clear();
        return true;
    });
    if (!transfer.items)
        return;
    auto* const list = static_cast<js::ArrayObject*>(transfer.items);
    list->set_length(0);
    for (std::string const& key : keys) {
        js::Object* item = nullptr;
        for (auto const& [kept, object] : transfer.item_objects) {
            if (kept == key)
                item = object;
        }
        if (!item) {
            item = interp.heap().allocate<DataTransferItemObject>(in.prototype("DataTransferItem"), transfer, key);
            interp.root(js::Value::object(item));
            transfer.item_objects.emplace_back(key, item);
        }
        list->push(js::Value::object(item));
    }
}

DataTransferItemObject* item_this(js::Interpreter& interp, js::Value const& this_value)
{
    auto* const item = this_value.is_object() ? dynamic_cast<DataTransferItemObject*>(this_value.as_object()) : nullptr;
    if (item == nullptr)
        interp.throw_type_error("Illegal invocation");
    return item;
}

// What an item stands for now: its string's place, or its file.
struct ItemEntry {
    std::pair<std::string, std::string> const* string = nullptr;
    js::Object* file = nullptr;
};
ItemEntry entry_of(DataTransferItemObject const& item)
{
    ItemEntry entry;
    if (item.key.starts_with("s:")) {
        for (auto const& kept : item.owner->data) {
            if ("s:" + kept.first == item.key)
                entry.string = &kept;
        }
    } else if (item.key.starts_with("f:")) {
        for (js::Object* const file : item.owner->file_objects) {
            if (file_item_key(file) == item.key)
                entry.file = file;
        }
    }
    return entry;
}

FileEntryObject* entry_this(js::Interpreter& interp, js::Value const& this_value)
{
    auto* const found = this_value.is_object() ? dynamic_cast<FileEntryObject*>(this_value.as_object()) : nullptr;
    if (found == nullptr)
        interp.throw_type_error("Illegal invocation");
    return found;
}

DataTransferItemListObject* list_this(js::Interpreter& interp, js::Value const& this_value)
{
    auto* const list = this_value.is_object() ? dynamic_cast<DataTransferItemListObject*>(this_value.as_object()) : nullptr;
    if (list == nullptr)
        interp.throw_type_error("Illegal invocation");
    return list;
}

void define_table_events(Realm::Internals& in, bool eager)
{
    js::Interpreter& interpreter = in.interpreter;
    for (std::size_t i = 0; i < std::size(table_events); ++i) {
        TableEvent const& entry = table_events[i];
        if (entry.eager != eager)
            continue;
        js::Object* const prototype = entry.constructible
            ? define_interface(in, entry.name, in.prototype(entry.parent), table_event_construct, 1)
            : define_interface(in, entry.name, in.prototype(entry.parent));
        for (std::size_t slot = 0; slot < entry.members.size(); ++slot) {
            bool const writable = entry.name == "BeforeUnloadEvent";
            define_plain_attribute(interpreter, *prototype, entry.members[slot].name, table_member_get, writable ? return_value_set : nullptr,
                MemberKind::Plain, static_cast<std::uint32_t>(i << 8 | slot));
        }
    }
}

void install_table_events(Realm::Internals& in, js::Object& array_prototype)
{
    js::Interpreter& interpreter = in.interpreter;
    define_table_events(in, false);

    // TouchEvent's modifier keys, and Touch with the TouchList of them.
    js::Object& touch_event = *in.prototype("TouchEvent");
    event_getter(in, touch_event, "ctrlKey", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.ctrl_key); });
    event_getter(in, touch_event, "shiftKey", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.shift_key); });
    event_getter(in, touch_event, "altKey", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.alt_key); });
    event_getter(in, touch_event, "metaKey", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.meta_key); });
    js::Object* const touch = define_interface(in, "Touch", nullptr, construct_touch, 1);
    for (std::size_t i = 0; i < std::size(touch_number_names); ++i)
        define_plain_attribute(interpreter, *touch, touch_number_names[i], touch_number_get, nullptr, MemberKind::Plain, static_cast<std::uint32_t>(i));
    define_getter(in, *touch, "target", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const self = this_value.is_object() ? dynamic_cast<TouchObject*>(this_value.as_object()) : nullptr;
        if (self == nullptr)
            return interp.throw_type_error("Illegal invocation");
        return self->target;
    });
    define_getter(in, *touch, "touchType", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const self = this_value.is_object() ? dynamic_cast<TouchObject*>(this_value.as_object()) : nullptr;
        if (self == nullptr)
            return interp.throw_type_error("Illegal invocation");
        return internals_of(interp).string(self->touch_type);
    });
    // TouchList and FileList: lists over arrays, as NodeList is.
    auto const item = [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        if (!collection_length(this_value))
            return interp.throw_type_error("Illegal invocation");
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        return collection_item(this_value, to_unsigned_long(*index));
    };
    for (std::string_view const name : { "TouchList", "FileList" })
        define_operation(interpreter, *define_interface(in, name, &array_prototype), "item", 1, item);

    // DataTransfer, constructible, and its item list.
    js::Object* const transfer = define_interface(in, "DataTransfer", nullptr, [](js::Interpreter& interp, Args, js::Object*) -> Native {
        return js::Value::object(interp.heap().allocate<DataTransferObject>(internals_of(interp).prototype("DataTransfer")));
    });
    define_operation(interpreter, *transfer, "setData", 2, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        DataTransferObject* const self = data_transfer_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        std::optional<std::string> format = internals_of(interp).to_utf8(js::argument(args, 0));
        std::optional<std::string> data = format ? internals_of(interp).to_utf8(js::argument(args, 1)) : std::nullopt;
        if (!data)
            return std::nullopt;
        if (!self->read_only && !self->protected_mode) {
            set_data(*self, data_format(std::move(*format)), std::move(*data));
            refresh_transfer(internals_of(interp), *self);
        }
        return js::Value::undefined();
    });
    define_operation(interpreter, *transfer, "getData", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        DataTransferObject* const self = data_transfer_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        std::optional<std::string> format = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!format)
            return std::nullopt;
        std::string const wanted = data_format(std::move(*format));
        if (self->protected_mode)
            return internals_of(interp).string("");
        for (auto const& [kept, value] : self->data) {
            if (kept == wanted)
                return internals_of(interp).string(value);
        }
        return internals_of(interp).string("");
    });
    define_operation(interpreter, *transfer, "clearData", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        DataTransferObject* const self = data_transfer_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        if (self->read_only || self->protected_mode)
            return js::Value::undefined();
        // (The strings only: clearData leaves the files, §6.11.3.)
        if (js::argument(args, 0).is_undefined()) {
            self->data.clear();
            refresh_transfer(internals_of(interp), *self);
            return js::Value::undefined();
        }
        std::optional<std::string> format = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!format)
            return std::nullopt;
        std::string const wanted = data_format(std::move(*format));
        std::erase_if(self->data, [&](auto const& entry) { return entry.first == wanted; });
        refresh_transfer(internals_of(interp), *self);
        return js::Value::undefined();
    });
    define_operation(interpreter, *transfer, "setDragImage", 3, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        return data_transfer_this(interp, this_value) == nullptr ? Native(std::nullopt) : Native(js::Value::undefined());
    });
    define_getter(in, *transfer, "types", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        DataTransferObject* const self = data_transfer_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        js::Interpreter::Roots const roots(interp);
        js::ArrayObject* const types = interp.new_array();
        interp.root(js::Value::object(types));
        for (auto const& [format, value] : self->data)
            types->push(interp.root(internals_of(interp).string(format)));
        if (self->file_count() > 0)
            types->push(interp.root(internals_of(interp).string("Files")));
        types->prevent_extensions();
        return js::Value::object(types);
    });
    define_getter(in, *transfer, "files", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        DataTransferObject* const self = data_transfer_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        // While the store is protected its files are not to be seen.
        if (self->protected_mode)
            return empty_file_list(internals_of(interp));
        if (self->files == nullptr) {
            Realm::Internals& internals = internals_of(interp);
            js::Interpreter::Roots const roots(interp);
            self->files = interp.root(empty_file_list(internals)).as_object();
            refresh_transfer(internals, *self);
        }
        return js::Value::object(self->files);
    });
    define_getter(in, *transfer, "items", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        DataTransferObject* const self = data_transfer_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        if (self->items == nullptr) {
            js::Interpreter::Roots const roots(interp);
            self->items = interp.heap().allocate<DataTransferItemListObject>(internals_of(interp).prototype("DataTransferItemList"), *self);
            interp.root(js::Value::object(self->items));
            refresh_transfer(internals_of(interp), *self);
        }
        return js::Value::object(self->items);
    });
    for (bool const allowed : { false, true }) {
        define_getter(
            in, *transfer, allowed ? "effectAllowed" : "dropEffect",
            allowed ? +[](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                DataTransferObject* const self = data_transfer_this(interp, this_value);
                return self == nullptr ? Native(std::nullopt) : Native(internals_of(interp).string(self->effect_allowed));
            }
                    : +[](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                          DataTransferObject* const self = data_transfer_this(interp, this_value);
                          return self == nullptr ? Native(std::nullopt) : Native(internals_of(interp).string(self->drop_effect));
                      },
            allowed ? +[](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                DataTransferObject* const self = data_transfer_this(interp, this_value);
                std::optional<std::string> value = self != nullptr ? internals_of(interp).to_utf8(js::argument(args, 0)) : std::nullopt;
                if (!value)
                    return std::nullopt;
                static constexpr std::string_view known[] = { "none", "copy", "copyLink", "copyMove", "link", "linkMove", "move", "all", "uninitialized" };
                bool const settable = !self->in_drag || (!self->read_only && !self->protected_mode);
                if (settable && std::find(std::begin(known), std::end(known), *value) != std::end(known))
                    self->effect_allowed = std::move(*value);
                return js::Value::undefined();
            }
                    : +[](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                          DataTransferObject* const self = data_transfer_this(interp, this_value);
                          std::optional<std::string> value = self != nullptr ? internals_of(interp).to_utf8(js::argument(args, 0)) : std::nullopt;
                          if (!value)
                              return std::nullopt;
                          if (*value == "none" || *value == "copy" || *value == "link" || *value == "move")
                              self->drop_effect = std::move(*value);
                          return js::Value::undefined();
                      });
    }
    // DataTransferItemList (§6.11.3.2): the items held as an array's
    // elements, kept live, under an interface of its own (not Array's).
    js::Object* const items = define_interface(in, "DataTransferItemList", nullptr);
    define_getter(in, *items, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        DataTransferItemListObject* const self = list_this(interp, this_value);
        return self ? Native(js::Value::number(self->length())) : Native(std::nullopt);
    });
    define_operation(interpreter, *items, "add", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        DataTransferItemListObject* const self = list_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        DataTransferObject& owner = *self->owner;
        js::Value const first = js::argument(args, 0);
        auto* const file = first.is_object() ? dynamic_cast<BlobObject*>(first.as_object()) : nullptr;
        if (file != nullptr && file->is_file) {
            if (!owner.writable())
                return js::Value::null();
            make_files(internals, owner);
            owner.file_objects.push_back(file);
        } else {
            if (args.size() < 2 && file == nullptr && !first.is_object())
                return interp.throw_type_error("Failed to execute 'add' on 'DataTransferItemList': 2 arguments required, but only 1 present.");
            std::optional<std::string> data = internals.to_utf8(first);
            std::optional<std::string> type = data ? internals.to_utf8(js::argument(args, 1)) : std::nullopt;
            if (!type)
                return std::nullopt;
            if (!owner.writable())
                return js::Value::null();
            std::string const format = data_format(std::move(*type));
            for (auto const& entry : owner.data) {
                if (entry.first == format)
                    return internals.throw_dom_exception("NotSupportedError", "Failed to execute 'add' on 'DataTransferItemList': An item already exists for type '" + format + "'.");
            }
            owner.data.emplace_back(format, std::move(*data));
        }
        refresh_transfer(internals, owner);
        return static_cast<js::ArrayObject*>(owner.items)->element(static_cast<js::ArrayObject*>(owner.items)->length() - 1);
    });
    define_operation(interpreter, *items, "remove", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        DataTransferItemListObject* const self = list_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        DataTransferObject& owner = *self->owner;
        if (!owner.writable())
            return internals_of(interp).throw_dom_exception("InvalidStateError", "Failed to execute 'remove' on 'DataTransferItemList': The list is not writable.");
        std::size_t const at = to_unsigned_long(*index);
        if (at < owner.data.size()) {
            owner.data.erase(owner.data.begin() + static_cast<std::ptrdiff_t>(at));
        } else if (at - owner.data.size() < owner.file_count()) {
            make_files(internals_of(interp), owner);
            owner.file_objects.erase(owner.file_objects.begin() + static_cast<std::ptrdiff_t>(at - owner.data.size()));
        }
        refresh_transfer(internals_of(interp), owner);
        return js::Value::undefined();
    });
    define_operation(interpreter, *items, "clear", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        DataTransferItemListObject* const self = list_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        DataTransferObject& owner = *self->owner;
        if (!owner.writable())
            return js::Value::undefined();
        owner.data.clear();
        owner.chosen.clear();
        owner.file_objects.clear();
        owner.files_made = true;
        refresh_transfer(internals_of(interp), owner);
        return js::Value::undefined();
    });

    // DataTransferItem (§6.11.3.3).
    js::Object* const item_interface = define_interface(in, "DataTransferItem", nullptr);
    define_getter(in, *item_interface, "kind", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        DataTransferItemObject* const self = item_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        ItemEntry const entry = entry_of(*self);
        return internals_of(interp).string(entry.string ? "string" : entry.file ? "file" : "");
    });
    define_getter(in, *item_interface, "type", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        DataTransferItemObject* const self = item_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        ItemEntry const entry = entry_of(*self);
        if (entry.string)
            return internals_of(interp).string(entry.string->first);
        if (entry.file)
            return internals_of(interp).string(static_cast<BlobObject*>(entry.file)->type);
        return internals_of(interp).string("");
    });
    // getAsString(callback): the string, to the callback in a task, when
    // the store may be read.
    define_operation(interpreter, *item_interface, "getAsString", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        DataTransferItemObject* const self = item_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        js::Value const callback = js::argument(args, 0);
        if (!callback.is_nullish() && !js::Interpreter::is_callable(callback))
            return interp.throw_type_error("Failed to execute 'getAsString' on 'DataTransferItem': The callback provided as parameter 1 is not a function.");
        ItemEntry const entry = entry_of(*self);
        if (!js::Interpreter::is_callable(callback) || !entry.string || !self->owner->readable())
            return js::Value::undefined();
        Realm::Internals& internals = internals_of(interp);
        auto held = std::make_shared<js::Persistent>(interp.heap(), callback);
        internals.post_task([&internals, held, text = entry.string->second] {
            Realm::Internals::Entry const in_task(internals);
            js::Interpreter& inner = internals.interpreter;
            js::Interpreter::Roots const task_roots(inner);
            js::Value const arguments[] = { inner.root(internals.string(text)) };
            internals.call_reporting(held->value(), js::Value::undefined(), arguments, "getAsString");
        });
        return js::Value::undefined();
    });
    define_operation(interpreter, *item_interface, "getAsFile", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        DataTransferItemObject* const self = item_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        ItemEntry const entry = entry_of(*self);
        if (!entry.file || !self->owner->readable())
            return js::Value::null();
        return js::Value::object(entry.file);
    });
    // webkitGetAsEntry(): a file's entry, as both engines give one.
    define_operation(interpreter, *item_interface, "webkitGetAsEntry", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        DataTransferItemObject* const self = item_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        ItemEntry const entry = entry_of(*self);
        if (!entry.file || !self->owner->readable())
            return js::Value::null();
        auto* const made = interp.heap().allocate<FileEntryObject>(internals_of(interp).prototype("FileSystemFileEntry"));
        made->file = entry.file;
        made->name = static_cast<BlobObject*>(entry.file)->name;
        return js::Value::object(made);
    });

    // FileSystemEntry and FileSystemFileEntry (File and Directory Entries
    // API): a dropped file's name, its place ("/" and the name), and the
    // File itself, handed to a callback in a task.
    js::Object* const entry_interface = define_interface(in, "FileSystemEntry", nullptr);
    js::Object* const file_entry = define_interface(in, "FileSystemFileEntry", entry_interface);
    define_getter(in, *entry_interface, "isFile", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        return entry_this(interp, this_value) ? Native(js::Value::boolean(true)) : Native(std::nullopt);
    });
    define_getter(in, *entry_interface, "isDirectory", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        return entry_this(interp, this_value) ? Native(js::Value::boolean(false)) : Native(std::nullopt);
    });
    define_getter(in, *entry_interface, "name", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        FileEntryObject* const self = entry_this(interp, this_value);
        return self ? Native(internals_of(interp).string(self->name)) : Native(std::nullopt);
    });
    define_getter(in, *entry_interface, "fullPath", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        FileEntryObject* const self = entry_this(interp, this_value);
        return self ? Native(internals_of(interp).string("/" + self->name)) : Native(std::nullopt);
    });
    define_operation(interpreter, *file_entry, "file", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        FileEntryObject* const self = entry_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        js::Value const success = js::argument(args, 0);
        if (!js::Interpreter::is_callable(success))
            return interp.throw_type_error("Failed to execute 'file' on 'FileSystemFileEntry': parameter 1 is not of type 'Function'.");
        Realm::Internals& internals = internals_of(interp);
        auto held = std::make_shared<js::Persistent>(interp.heap(), success);
        auto file = std::make_shared<js::Persistent>(interp.heap(), js::Value::object(self->file));
        internals.post_task([&internals, held, file] {
            Realm::Internals::Entry const in_task(internals);
            js::Interpreter::Roots const task_roots(internals.interpreter);
            js::Value const arguments[] = { file->value() };
            internals.call_reporting(held->value(), js::Value::undefined(), arguments, "FileSystemFileEntry.file");
        });
        return js::Value::undefined();
    });
}

}

// The interfaces the table declares, Touch and its list, DataTransfer: a
// group of their own, which a realm does without until one is asked for.
void install_event_interfaces(Realm::Internals& in)
{
    js::Heap::NoCollect const guard(in.interpreter.heap());
    install_table_events(in, *in.interpreter.intrinsics().array_prototype);
}

// --- The interfaces -------------------------------------------------------------------------

void install_events(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());

    // EventTarget, constructible: a page makes its own event buses.
    js::Object* event_target = define_interface(in, "EventTarget", nullptr,
        [](js::Interpreter& interp, Args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            return js::Value::object(interp.heap().allocate<EventTargetObject>(internals.prototype("EventTarget")));
        });
    define_operation(interpreter, *event_target, "addEventListener", 2, add_event_listener);
    define_operation(interpreter, *event_target, "removeEventListener", 2, remove_event_listener);
    define_operation(interpreter, *event_target, "dispatchEvent", 1, dispatch_event_native);
    // The window reaches these through its prototype chain; a bare
    // addEventListener(…) calls them with an undefined `this`, which is the
    // realm's window (see event_target_of).

    // Event.
    js::Object* event = define_interface(in, "Event", nullptr, event_constructor("Event"), 1);
    event_getter(in, *event, "type", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.type); });
    event_getter(in, *event, "target", [](Realm::Internals&, EventObject& e) { return e.target.is_undefined() ? js::Value::null() : e.target; });
    event_getter(in, *event, "srcElement", [](Realm::Internals&, EventObject& e) { return e.target.is_undefined() ? js::Value::null() : e.target; });
    event_getter(in, *event, "currentTarget", [](Realm::Internals&, EventObject& e) { return e.current_target.is_undefined() ? js::Value::null() : e.current_target; });
    event_getter(in, *event, "eventPhase", [](Realm::Internals&, EventObject& e) { return js::Value::number(static_cast<int>(e.phase)); });
    event_getter(in, *event, "bubbles", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.bubbles); });
    event_getter(in, *event, "cancelable", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.cancelable); });
    event_getter(in, *event, "composed", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.composed); });
    event_getter(in, *event, "defaultPrevented", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.default_prevented); });
    event_getter(in, *event, "isTrusted", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.is_trusted); });
    event_getter(in, *event, "timeStamp", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.time_stamp); });
    define_getter(in, *event, "returnValue",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<EventObject*> const e = this_event(interp, this_value);
            if (!e)
                return std::nullopt;
            return js::Value::boolean(!(*e)->default_prevented);
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<EventObject*> const e = this_event(interp, this_value);
            if (!e)
                return std::nullopt;
            if (!js::Interpreter::to_boolean(js::argument(args, 0)) && (*e)->cancelable && !(*e)->in_passive_listener)
                (*e)->default_prevented = true;
            return js::Value::undefined();
        });
    define_getter(in, *event, "cancelBubble",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<EventObject*> const e = this_event(interp, this_value);
            if (!e)
                return std::nullopt;
            return js::Value::boolean((*e)->stop_propagation);
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<EventObject*> const e = this_event(interp, this_value);
            if (!e)
                return std::nullopt;
            if (js::Interpreter::to_boolean(js::argument(args, 0)))
                (*e)->stop_propagation = true;
            return js::Value::undefined();
        });
    define_operation(interpreter, *event, "preventDefault", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<EventObject*> const e = this_event(interp, this_value);
        if (!e)
            return std::nullopt;
        if ((*e)->cancelable && !(*e)->in_passive_listener)
            (*e)->default_prevented = true;
        return js::Value::undefined();
    });
    define_operation(interpreter, *event, "stopPropagation", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<EventObject*> const e = this_event(interp, this_value);
        if (!e)
            return std::nullopt;
        (*e)->stop_propagation = true;
        return js::Value::undefined();
    });
    define_operation(interpreter, *event, "stopImmediatePropagation", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<EventObject*> const e = this_event(interp, this_value);
        if (!e)
            return std::nullopt;
        (*e)->stop_propagation = true;
        (*e)->stop_immediate = true;
        return js::Value::undefined();
    });
    define_operation(interpreter, *event, "composedPath", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<EventObject*> const e = this_event(interp, this_value);
        if (!e)
            return std::nullopt;
        // The event's path as the current target may see it (DOM §2.9
        // composedPath()): everything on it but what lies inside a closed
        // shadow tree the current target is not itself in. A listener on
        // an ancestor learns from its first entry where the event began.
        js::Interpreter::Roots const roots(interp);
        js::ArrayObject* composed = interp.new_array();
        interp.root(js::Value::object(composed));
        std::vector<EventObject::PathEntry> const& path = (*e)->path;
        if (path.empty() || !(*e)->current_target.is_object())
            return js::Value::object(composed);
        js::Object* const current = (*e)->current_target.as_object();
        std::size_t current_index = 0;
        int current_level = 0;
        for (std::size_t i = path.size(); i-- > 0;) {
            if (path[i].root_of_closed_tree)
                ++current_level;
            if (path[i].invocation_target == current) {
                current_index = i;
                break;
            }
            if (path[i].slot_in_closed_tree)
                --current_level;
        }
        std::vector<js::Object*> before; // nearest to the current target first
        int level = current_level;
        int max_level = current_level;
        for (std::size_t i = current_index; i-- > 0;) {
            if (path[i].root_of_closed_tree)
                ++level;
            if (level <= max_level)
                before.push_back(path[i].invocation_target);
            if (path[i].slot_in_closed_tree) {
                --level;
                max_level = std::min(max_level, level);
            }
        }
        for (std::size_t i = before.size(); i-- > 0;)
            composed->push(js::Value::object(before[i]));
        composed->push(js::Value::object(current));
        level = current_level;
        max_level = current_level;
        for (std::size_t i = current_index + 1; i < path.size(); ++i) {
            if (path[i].slot_in_closed_tree)
                ++level;
            if (level <= max_level)
                composed->push(js::Value::object(path[i].invocation_target));
            if (path[i].root_of_closed_tree) {
                --level;
                max_level = std::min(max_level, level);
            }
        }
        return js::Value::object(composed);
    });
    define_operation(interpreter, *event, "initEvent", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<EventObject*> const e = this_event(interp, this_value);
        if (!e)
            return std::nullopt;
        if ((*e)->dispatching)
            return js::Value::undefined();
        std::optional<std::string> type = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!type)
            return std::nullopt;
        (*e)->type = std::move(*type);
        (*e)->bubbles = js::Interpreter::to_boolean(js::argument(args, 1));
        (*e)->cancelable = js::Interpreter::to_boolean(js::argument(args, 2));
        (*e)->initialized = true;
        (*e)->default_prevented = false;
        (*e)->is_trusted = false;
        (*e)->target = js::Value::null();
        return js::Value::undefined();
    });
    for (auto const& [name, value] : { std::pair { "NONE", 0 }, std::pair { "CAPTURING_PHASE", 1 }, std::pair { "AT_TARGET", 2 },
             std::pair { "BUBBLING_PHASE", 3 } }) {
        event->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
        std::optional<js::Value> const constructor = event->get(interpreter, interpreter.key("constructor"), js::Value::object(event));
        if (constructor && constructor->is_object())
            constructor->as_object()->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
    }

    // CustomEvent.
    js::Object* custom_event = define_interface(in, "CustomEvent", event, event_constructor("CustomEvent"), 1);
    event_getter(in, *custom_event, "detail", [](Realm::Internals&, EventObject& e) { return e.detail_value.is_undefined() ? js::Value::null() : e.detail_value; });
    define_operation(interpreter, *custom_event, "initCustomEvent", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<EventObject*> const e = this_event(interp, this_value);
        if (!e)
            return std::nullopt;
        if ((*e)->dispatching)
            return js::Value::undefined();
        std::optional<std::string> type = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!type)
            return std::nullopt;
        (*e)->type = std::move(*type);
        (*e)->bubbles = js::Interpreter::to_boolean(js::argument(args, 1));
        (*e)->cancelable = js::Interpreter::to_boolean(js::argument(args, 2));
        (*e)->detail_value = js::argument(args, 3);
        (*e)->initialized = true;
        return js::Value::undefined();
    });

    // UIEvent and the events under it.
    js::Object* ui_event = define_interface(in, "UIEvent", event, event_constructor("UIEvent"), 1);
    event_getter(in, *ui_event, "view", [](Realm::Internals& internals, EventObject&) { return js::Value::object(internals.window_proxy()); });
    event_getter(in, *ui_event, "detail", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.detail); });
    event_getter(in, *ui_event, "which", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.key_code ? e.key_code : e.button + 1); });
    define_operation(interpreter, *ui_event, "initUIEvent", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<EventObject*> const e = this_event(interp, this_value);
        if (!e)
            return std::nullopt;
        std::optional<std::string> type = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!type)
            return std::nullopt;
        (*e)->type = std::move(*type);
        (*e)->bubbles = js::Interpreter::to_boolean(js::argument(args, 1));
        (*e)->cancelable = js::Interpreter::to_boolean(js::argument(args, 2));
        (*e)->initialized = true;
        return js::Value::undefined();
    });

    js::Object* mouse_event = define_interface(in, "MouseEvent", ui_event, event_constructor("MouseEvent"), 1);
    event_getter(in, *mouse_event, "clientX", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.client_x); });
    event_getter(in, *mouse_event, "clientY", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.client_y); });
    event_getter(in, *mouse_event, "x", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.client_x); });
    event_getter(in, *mouse_event, "y", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.client_y); });
    event_getter(in, *mouse_event, "screenX", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.screen_x); });
    event_getter(in, *mouse_event, "screenY", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.screen_y); });
    event_getter(in, *mouse_event, "pageX", [](Realm::Internals& internals, EventObject& e) {
        int const scroll = internals.hooks.scroll_position ? internals.hooks.scroll_position(*internals.document).first : 0;
        return js::Value::number(e.client_x + scroll);
    });
    event_getter(in, *mouse_event, "pageY", [](Realm::Internals& internals, EventObject& e) {
        int const scroll = internals.hooks.scroll_position ? internals.hooks.scroll_position(*internals.document).second : 0;
        return js::Value::number(e.client_y + scroll);
    });
    event_getter(in, *mouse_event, "offsetX", [](Realm::Internals& internals, EventObject& e) { return js::Value::number(offset_in_target(internals, e).first); });
    event_getter(in, *mouse_event, "offsetY", [](Realm::Internals& internals, EventObject& e) { return js::Value::number(offset_in_target(internals, e).second); });
    event_getter(in, *mouse_event, "movementX", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.movement_x); });
    event_getter(in, *mouse_event, "movementY", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.movement_y); });
    event_getter(in, *mouse_event, "button", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.button); });
    event_getter(in, *mouse_event, "buttons", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.buttons); });
    event_getter(in, *mouse_event, "relatedTarget", [](Realm::Internals&, EventObject& e) { return e.related_target.is_undefined() ? js::Value::null() : e.related_target; });
    for (js::Object* proto : { mouse_event }) {
        event_getter(in, *proto, "ctrlKey", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.ctrl_key); });
        event_getter(in, *proto, "shiftKey", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.shift_key); });
        event_getter(in, *proto, "altKey", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.alt_key); });
        event_getter(in, *proto, "metaKey", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.meta_key); });
    }
    auto const modifier_state = [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<EventObject*> const e = this_event(interp, this_value);
        if (!e)
            return std::nullopt;
        std::optional<std::string> const key = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!key)
            return std::nullopt;
        if (*key == "Control")
            return js::Value::boolean((*e)->ctrl_key);
        if (*key == "Shift")
            return js::Value::boolean((*e)->shift_key);
        if (*key == "Alt")
            return js::Value::boolean((*e)->alt_key);
        if (*key == "Meta")
            return js::Value::boolean((*e)->meta_key);
        return js::Value::boolean(false);
    };
    define_operation(interpreter, *mouse_event, "getModifierState", 1, modifier_state);
    define_operation(interpreter, *mouse_event, "initMouseEvent", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<EventObject*> const e = this_event(interp, this_value);
        if (!e)
            return std::nullopt;
        std::optional<std::string> type = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!type)
            return std::nullopt;
        EventObject& ev = **e;
        ev.type = std::move(*type);
        ev.bubbles = js::Interpreter::to_boolean(js::argument(args, 1));
        ev.cancelable = js::Interpreter::to_boolean(js::argument(args, 2));
        auto const number_at = [&](std::size_t index) {
            std::optional<double> const value = interp.to_number(js::argument(args, index));
            return value ? static_cast<int>(*value) : 0;
        };
        ev.detail = number_at(4);
        ev.screen_x = number_at(5);
        ev.screen_y = number_at(6);
        ev.client_x = number_at(7);
        ev.client_y = number_at(8);
        ev.ctrl_key = js::Interpreter::to_boolean(js::argument(args, 9));
        ev.alt_key = js::Interpreter::to_boolean(js::argument(args, 10));
        ev.shift_key = js::Interpreter::to_boolean(js::argument(args, 11));
        ev.meta_key = js::Interpreter::to_boolean(js::argument(args, 12));
        ev.button = number_at(13);
        ev.related_target = js::argument(args, 14);
        ev.initialized = true;
        return js::Value::undefined();
    });

    js::Object* pointer_event = define_interface(in, "PointerEvent", mouse_event, event_constructor("PointerEvent"), 1);
    event_getter(in, *pointer_event, "pointerId", [](Realm::Internals&, EventObject&) { return js::Value::number(1); });
    event_getter(in, *pointer_event, "pointerType", [](Realm::Internals& internals, EventObject&) { return internals.string("mouse"); });
    event_getter(in, *pointer_event, "isPrimary", [](Realm::Internals&, EventObject&) { return js::Value::boolean(true); });
    event_getter(in, *pointer_event, "pressure", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.buttons ? 0.5 : 0); });
    event_getter(in, *pointer_event, "width", [](Realm::Internals&, EventObject&) { return js::Value::number(1); });
    event_getter(in, *pointer_event, "height", [](Realm::Internals&, EventObject&) { return js::Value::number(1); });

    js::Object* wheel_event = define_interface(in, "WheelEvent", mouse_event, event_constructor("WheelEvent"), 1);
    event_getter(in, *wheel_event, "deltaX", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.delta_x); });
    event_getter(in, *wheel_event, "deltaY", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.delta_y); });
    event_getter(in, *wheel_event, "deltaZ", [](Realm::Internals&, EventObject&) { return js::Value::number(0); });
    event_getter(in, *wheel_event, "deltaMode", [](Realm::Internals&, EventObject&) { return js::Value::number(0); });
    for (auto const& [name, value] : { std::pair { "DOM_DELTA_PIXEL", 0 }, std::pair { "DOM_DELTA_LINE", 1 }, std::pair { "DOM_DELTA_PAGE", 2 } })
        wheel_event->put(interpreter.key(name), js::Value::number(value), js::Enumerable);

    js::Object* keyboard_event = define_interface(in, "KeyboardEvent", ui_event, event_constructor("KeyboardEvent"), 1);
    event_getter(in, *keyboard_event, "key", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.key); });
    event_getter(in, *keyboard_event, "code", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.code); });
    event_getter(in, *keyboard_event, "keyCode", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.key_code); });
    event_getter(in, *keyboard_event, "charCode", [](Realm::Internals&, EventObject& e) {
        // The legacy charCode of a printable key on keypress: its code point.
        if (e.type != "keypress" || e.key.empty())
            return js::Value::number(0);
        std::u16string const units = js::utf16_from_utf8(e.key);
        return js::Value::number(units.size() == 1 ? units[0] : 0);
    });
    event_getter(in, *keyboard_event, "location", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.key_location); });
    event_getter(in, *keyboard_event, "repeat", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.repeat); });
    event_getter(in, *keyboard_event, "isComposing", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.is_composing); });
    event_getter(in, *keyboard_event, "ctrlKey", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.ctrl_key); });
    event_getter(in, *keyboard_event, "shiftKey", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.shift_key); });
    event_getter(in, *keyboard_event, "altKey", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.alt_key); });
    event_getter(in, *keyboard_event, "metaKey", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.meta_key); });
    define_operation(interpreter, *keyboard_event, "getModifierState", 1, modifier_state);
    for (auto const& [name, value] : { std::pair { "DOM_KEY_LOCATION_STANDARD", 0 }, std::pair { "DOM_KEY_LOCATION_LEFT", 1 },
             std::pair { "DOM_KEY_LOCATION_RIGHT", 2 }, std::pair { "DOM_KEY_LOCATION_NUMPAD", 3 } })
        keyboard_event->put(interpreter.key(name), js::Value::number(value), js::Enumerable);

    js::Object* input_event = define_interface(in, "InputEvent", ui_event, event_constructor("InputEvent"), 1);
    event_getter(in, *input_event, "data", [](Realm::Internals& internals, EventObject& e) {
        return e.data_null ? js::Value::null() : internals.string(e.data);
    });
    // getTargetRanges(): the StaticRanges a beforeinput is about to change,
    // a new array each time; none once the event is dispatched.
    define_operation(interpreter, *input_event, "getTargetRanges", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<EventObject*> const input = this_event(interp, this_value);
        if (!input)
            return std::nullopt;
        js::ArrayObject* const array = interp.new_array();
        if ((*input)->target_ranges.is_object() && (*input)->target_ranges_given) {
            // A script's own event: its ranges as they stand now.
            Realm::Internals& internals = internals_of(interp);
            js::Value const kept = (*input)->target_ranges;
            std::optional<js::Value> const length = interp.get(kept, "length");
            std::optional<double> const count = length ? interp.to_number(*length) : std::nullopt;
            for (int i = 0; count && i < static_cast<int>(*count); ++i) {
                std::optional<js::Value> const item = interp.get(kept, std::to_string(i));
                if (dom::Range const* const range = item ? live_range_of(*item) : nullptr)
                    array->push(js::Value::object(make_static_range(internals, *range->start_node, range->start_offset, *range->end_node, range->end_offset)));
            }
            return js::Value::object(array);
        }
        if ((*input)->target_ranges.is_object() && (*input)->dispatching) {
            js::Value const kept = (*input)->target_ranges;
            std::optional<js::Value> const length = interp.get(kept, "length");
            std::optional<double> const count = length ? interp.to_number(*length) : std::nullopt;
            for (int i = 0; count && i < static_cast<int>(*count); ++i) {
                if (std::optional<js::Value> const item = interp.get(kept, std::to_string(i)))
                    array->push(*item);
            }
        }
        return js::Value::object(array);
    });
    event_getter(in, *input_event, "inputType", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.input_type); });
    event_getter(in, *input_event, "isComposing", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.is_composing); });
    // A paste's or a drop's data rides the event (members[0]); typing has none.
    event_getter(in, *input_event, "dataTransfer", [](Realm::Internals&, EventObject& e) { return e.members.empty() ? js::Value::null() : e.members[0]; });

    js::Object* focus_event = define_interface(in, "FocusEvent", ui_event, event_constructor("FocusEvent"), 1);
    event_getter(in, *focus_event, "relatedTarget", [](Realm::Internals&, EventObject& e) { return e.related_target.is_undefined() ? js::Value::null() : e.related_target; });

    js::Object* pop_state_event = define_interface(in, "PopStateEvent", event, event_constructor("PopStateEvent"), 1);
    event_getter(in, *pop_state_event, "hasUAVisualTransition", [](Realm::Internals&, EventObject& e) { return e.members.empty() ? js::Value::boolean(false) : e.members[0]; });
    event_getter(in, *pop_state_event, "state", [](Realm::Internals&, EventObject& e) { return e.detail_value.is_undefined() ? js::Value::null() : e.detail_value; });

    // PromiseRejectionEvent (HTML §8.1.7.4): the promise is a required
    // member of its init, and any value there is resolved to one.
    js::Object* rejection_event = define_interface(
        in, "PromiseRejectionEvent", event,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            if (args.size() < 2)
                return too_few_arguments(interp, "PromiseRejectionEvent", "PromiseRejectionEvent", 2, args.size());
            std::optional<std::string> const type = internals.to_utf8(args[0]);
            if (!type)
                return std::nullopt;
            js::Value const init = args[1];
            if (!init.is_object())
                return interp.throw_type_error("Failed to construct 'PromiseRejectionEvent': parameter 2 is not of type 'PromiseRejectionEventInit'.");
            std::optional<bool> const bubbles = init_flag(interp, init, "bubbles", false);
            std::optional<bool> const cancelable = init_flag(interp, init, "cancelable", false);
            std::optional<bool> const composed = init_flag(interp, init, "composed", false);
            if (!bubbles || !cancelable || !composed)
                return std::nullopt;
            js::Interpreter::Roots const roots(interp);
            interp.root(init);
            std::optional<js::Value> const given = interp.get(init, "promise");
            if (!given)
                return std::nullopt;
            if (given->is_undefined())
                return interp.throw_type_error("Failed to construct 'PromiseRejectionEvent': Failed to read the 'promise' property from 'PromiseRejectionEventInit': Required member is undefined.");
            interp.root(*given);
            std::optional<js::Value> const promise = js::promise_resolve(interp, js::Value::object(interp.intrinsics().promise_constructor), *given);
            if (!promise)
                return std::nullopt;
            interp.root(*promise);
            std::optional<js::Value> const reason = interp.get(init, "reason");
            if (!reason)
                return std::nullopt;
            interp.root(*reason);
            EventObject* made = internals.new_event("PromiseRejectionEvent", *type, *bubbles, *cancelable);
            made->composed = *composed;
            made->promise_value = *promise;
            made->detail_value = *reason;
            return js::Value::object(made);
        },
        2);
    event_getter(in, *rejection_event, "promise", [](Realm::Internals&, EventObject& e) { return e.promise_value; });
    event_getter(in, *rejection_event, "reason", [](Realm::Internals&, EventObject& e) { return e.detail_value; });

    // ToggleEvent (HTML §2.6.6): a details element opened or closed.
    js::Object* snap_event = define_interface(in, "SnapEvent", event, event_constructor("SnapEvent"), 1);
    event_getter(in, *snap_event, "snapTargetBlock", [](Realm::Internals&, EventObject& e) { return e.detail_value.is_undefined() ? js::Value::null() : e.detail_value; });
    event_getter(in, *snap_event, "snapTargetInline", [](Realm::Internals&, EventObject& e) { return e.source_value.is_undefined() ? js::Value::null() : e.source_value; });
    js::Object* toggle_event = define_interface(in, "ToggleEvent", event, event_constructor("ToggleEvent"), 1);
    event_getter(in, *toggle_event, "oldState", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.old_state); });
    event_getter(in, *toggle_event, "source", [](Realm::Internals&, EventObject& e) { return e.source_value.is_undefined() ? js::Value::null() : e.source_value; });
    event_getter(in, *toggle_event, "newState", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.new_state); });

    // css-transitions-1 §6.1 and css-animations-1 §4.1: what a transition or a
    // CSS animation says of itself; the name is the property or the animation.
    js::Object* transition_event = define_interface(in, "TransitionEvent", event, event_constructor("TransitionEvent"), 1);
    event_getter(in, *transition_event, "animation", [](Realm::Internals&, EventObject& e) { return e.detail_value.is_undefined() ? js::Value::null() : e.detail_value; });
    event_getter(in, *transition_event, "propertyName", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.animation_name); });
    event_getter(in, *transition_event, "elapsedTime", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.elapsed_time); });
    event_getter(in, *transition_event, "pseudoElement", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.pseudo_element); });
    js::Object* animation_event = define_interface(in, "AnimationEvent", event, event_constructor("AnimationEvent"), 1);
    event_getter(in, *animation_event, "animation", [](Realm::Internals&, EventObject& e) { return e.detail_value.is_undefined() ? js::Value::null() : e.detail_value; });
    event_getter(in, *animation_event, "animationName", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.animation_name); });
    event_getter(in, *animation_event, "elapsedTime", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.elapsed_time); });
    event_getter(in, *animation_event, "pseudoElement", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.pseudo_element); });
    js::Object* progress_event = define_interface(in, "ProgressEvent", event, event_constructor("ProgressEvent"), 1);
    event_getter(in, *progress_event, "lengthComputable", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.length_computable); });
    event_getter(in, *progress_event, "loaded", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.loaded); });
    event_getter(in, *progress_event, "total", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.total); });
    // SubmitEvent (HTML §4.10.21.2): the button that submitted, kept as the
    // related target.
    js::Object* submit_event = define_interface(in, "SubmitEvent", event, event_constructor("SubmitEvent"), 1);
    event_getter(in, *submit_event, "submitter", [](Realm::Internals&, EventObject& e) { return e.related_target.is_undefined() ? js::Value::null() : e.related_target; });
    // CloseEvent (HTML §9.3.4): how a WebSocket ended.
    js::Object* close_event = define_interface(in, "CloseEvent", event, event_constructor("CloseEvent"), 1);
    event_getter(in, *close_event, "wasClean", [](Realm::Internals&, EventObject& e) { return js::Value::boolean(e.was_clean); });
    event_getter(in, *close_event, "code", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.close_code); });
    event_getter(in, *close_event, "reason", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.message); });
    // PageTransitionEvent, which every load fires; the table's others wait in
    // their group (install_event_interfaces).
    define_table_events(in, true);

    // ErrorEvent (HTML §8.1.4.3): an uncaught exception as its global is told
    // of it, and as a Worker is told of its worker's.
    js::Object* error_event = define_interface(in, "ErrorEvent", event, event_constructor("ErrorEvent"), 1);
    event_getter(in, *error_event, "message", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.message); });
    event_getter(in, *error_event, "filename", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.filename); });
    event_getter(in, *error_event, "lineno", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.lineno); });
    event_getter(in, *error_event, "colno", [](Realm::Internals&, EventObject& e) { return js::Value::number(e.colno); });
    event_getter(in, *error_event, "error", [](Realm::Internals&, EventObject& e) { return e.detail_value; });

    // MessageEvent (HTML §9.4.1): what a MessagePort or window.postMessage delivers.
    js::Object* message_event = define_interface(in, "MessageEvent", event, event_constructor("MessageEvent"), 1);
    event_getter(in, *message_event, "data", [](Realm::Internals&, EventObject& e) { return e.detail_value.is_undefined() ? js::Value::null() : e.detail_value; });
    event_getter(in, *message_event, "origin", [](Realm::Internals& internals, EventObject& e) { return internals.string(e.origin); });
    event_getter(in, *message_event, "lastEventId", [](Realm::Internals& internals, EventObject&) { return internals.string(""); });
    event_getter(in, *message_event, "source", [](Realm::Internals&, EventObject& e) { return e.source_value.is_undefined() ? js::Value::null() : e.source_value; });
    event_getter(in, *message_event, "ports", [](Realm::Internals& internals, EventObject& e) {
        return e.ports.is_nullish() ? js::Value::object(internals.interpreter.new_array()) : e.ports;
    });
    // (type, bubbles, cancelable, data, origin, lastEventId, source, ports)
    define_operation(interpreter, *message_event, "initMessageEvent", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<EventObject*> const e = this_event(interp, this_value);
        if (!e)
            return std::nullopt;
        std::optional<std::string> type = internals_of(interp).to_utf8(js::argument(args, 0));
        std::optional<std::string> origin = js::argument(args, 4).is_undefined() ? std::optional<std::string>("") : internals_of(interp).to_utf8(js::argument(args, 4));
        if (!type || !origin)
            return std::nullopt;
        if ((*e)->dispatching)
            return js::Value::undefined();
        (*e)->type = std::move(*type);
        (*e)->bubbles = js::Interpreter::to_boolean(js::argument(args, 1));
        (*e)->cancelable = js::Interpreter::to_boolean(js::argument(args, 2));
        (*e)->detail_value = args.size() > 3 ? args[3] : js::Value::null();
        (*e)->origin = std::move(*origin);
        (*e)->source_value = args.size() > 6 ? args[6] : js::Value::null();
        (*e)->ports = args.size() > 7 ? args[7] : js::Value::null();
        (*e)->initialized = true;
        return js::Value::undefined();
    });
}

js::Object* new_data_transfer(Realm::Internals& in, std::vector<std::pair<std::string, std::string>> data, bool read_only)
{
    auto* const transfer = in.interpreter.heap().allocate<DataTransferObject>(in.prototype("DataTransfer"));
    transfer->data = std::move(data);
    transfer->read_only = read_only;
    return transfer;
}

void set_data_transfer_files(Realm::Internals& in, js::Object& object, std::vector<dom::forms::ChosenFile> files)
{
    if (auto* const transfer = dynamic_cast<DataTransferObject*>(&object)) {
        transfer->chosen = std::move(files);
        transfer->file_objects.clear();
        transfer->files_made = false;
        refresh_transfer(in, *transfer);
    }
}

void set_data_transfer_data(Realm::Internals& in, js::Object& object, std::vector<std::pair<std::string, std::string>> data)
{
    if (auto* const transfer = dynamic_cast<DataTransferObject*>(&object)) {
        transfer->data = std::move(data);
        refresh_transfer(in, *transfer);
    }
}

std::vector<std::pair<std::string, std::string>> data_transfer_data(js::Object const& object)
{
    if (auto const* const transfer = dynamic_cast<DataTransferObject const*>(&object))
        return transfer->data;
    return {};
}

void set_drag_store_mode(js::Object& object, bool read_only, bool protected_mode)
{
    if (auto* const transfer = dynamic_cast<DataTransferObject*>(&object)) {
        transfer->in_drag = true;
        transfer->read_only = read_only;
        transfer->protected_mode = protected_mode;
    }
}

std::string data_transfer_effect(js::Object const& object, bool allowed)
{
    if (auto const* const transfer = dynamic_cast<DataTransferObject const*>(&object))
        return allowed ? transfer->effect_allowed : transfer->drop_effect;
    return "none";
}

void set_data_transfer_effect(js::Object& object, bool allowed, std::string value)
{
    if (auto* const transfer = dynamic_cast<DataTransferObject*>(&object))
        (allowed ? transfer->effect_allowed : transfer->drop_effect) = std::move(value);
}

}
