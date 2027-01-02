#include "bindings/ExtensionSource.h"
#include "bindings/Internal.h"
#include "core/Base64.h"
#include "core/Timeline.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

// Extension.js's place in the engine: a page served from an extension's own
// origin gets `chrome` and `browser` before any script of its own runs. The
// script is given the realm's global and a bridge to the host — who the
// extension is, its words, and one call that answers a method's name and
// its arguments as JSON (HostHooks::extension_call). A page of anything
// else gets none of it: without HostHooks::extension nothing is installed.

namespace sashfold::bindings {

namespace {

// Where the realm keeps the function its events go to, among the window's
// values, which the collector traces.
constexpr std::string_view dispatch_name = "extension events";
// The same for what an extension's world hears of its user scripts by, and
// for what a user script's world lets the extension's prepare it with.
constexpr std::string_view user_scripts_name = "extension user scripts";
constexpr std::string_view user_world_name = "extension user world";

// SASHFOLD_EXT_TRACE: 1 says every call of the extension API that failed on
// the error stream, 2 every call and every event handed to a script.
int extension_trace()
{
    static int const traced = [] {
        char const* const asked = std::getenv("SASHFOLD_EXT_TRACE");
        return asked ? std::atoi(asked) : 0;
    }();
    return traced;
}

std::string json_text(std::string_view text)
{
    std::string out = "\"";
    for (unsigned char const c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20) {
                static constexpr char digits[] = "0123456789abcdef";
                out += "\\u00";
                out.push_back(digits[c >> 4]);
                out.push_back(digits[c & 0x0F]);
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    out.push_back('"');
    return out;
}

}

void install_extension_api(Realm::Internals& in)
{
    if (!in.hooks.extension)
        return;
    std::optional<ExtensionContext> const context = in.hooks.extension();
    if (!context)
        return;
    static std::string const source = [] {
        std::string whole;
        for (std::string_view const part : extension_source_parts)
            whole += part;
        return whole;
    }();
    js::Interpreter& interpreter = in.interpreter;
    js::Interpreter::RealmScope const inside(interpreter, in.realm_record);
    js::Interpreter::Roots const roots(interpreter);
    js::Outcome const outcome = interpreter.run_script(source, "extension-api", true);
    if (!outcome.ok || !js::Interpreter::is_callable(outcome.value)) {
        std::cerr << "extension api: it did not install: " << interpreter.describe(outcome.value) << "\n";
        if (!outcome.ok)
            interpreter.clear_exception();
        return;
    }
    interpreter.root(outcome.value);

    js::Object* const bridge = interpreter.heap().allocate<js::Object>(nullptr);
    interpreter.root(js::Value::object(bridge));
    auto const put = [&](std::string_view name, js::Value value) { bridge->put(interpreter.key(name), value, js::builtin_attributes); };
    put("id", in.string(context->id));
    put("base", in.string(context->base_address));
    put("redirect", in.string(context->redirect_address));
    put("manifest", in.string(context->manifest_json));
    put("locale", in.string(context->ui_locale));
    put("version", in.string(SASHFOLD_VERSION));
    put("privateTab", js::Value::boolean(context->private_tab));
    put("privateAllowed", js::Value::boolean(context->private_allowed));
    // message(name, ...substitutions): the extension's word of that name,
    // or undefined when it has none.
    put("message", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        if (!internals.hooks.extension_message)
            return js::Value::undefined();
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        std::vector<std::string> substitutions;
        for (std::size_t i = 1; i < args.size(); ++i) {
            std::optional<std::string> text = internals.to_utf8(args[i]);
            if (!text)
                return std::nullopt;
            substitutions.push_back(std::move(*text));
        }
        std::optional<std::string> const found = internals.hooks.extension_message(*name, substitutions);
        return found ? internals.string(*found) : js::Value::undefined();
    })));
    // call(method, argumentsAsJson): the host's answer as JSON text,
    // { "result": … } or { "error": "…" }.
    put("call", js::Value::object(interpreter.new_native("", 2, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const method = internals.to_utf8(js::argument(args, 0));
        if (!method)
            return std::nullopt;
        std::optional<std::string> const arguments = internals.to_utf8(js::argument(args, 1));
        if (!arguments)
            return std::nullopt;
        if (!internals.hooks.extension_call)
            return internals.string("{\"error\":" + json_text(*method + " is not supported yet.") + "}");
        ExtensionAnswer const answer = internals.hooks.extension_call(*method, *arguments);
        if (int const traced = extension_trace(); traced >= 2 || (traced == 1 && !answer.error.empty())) {
            std::optional<ExtensionContext> const whose = internals.hooks.extension ? internals.hooks.extension() : std::nullopt;
            std::cerr << "ext: " << *method << (answer.error.empty() ? "" : " -> " + answer.error)
                      << (answer.pending != 0 ? " (answered later, as " + std::to_string(answer.pending) + ")" : "")
                      << (whose ? (whose->content ? " [content script]" : whose->background ? " [background]" : " [page]") : "") << "\n";
        }
        if (!answer.error.empty())
            return internals.string("{\"error\":" + json_text(answer.error) + "}");
        if (answer.pending != 0)
            return internals.string("{\"pending\":" + std::to_string(answer.pending) + "}");
        return internals.string("{\"result\":" + (answer.json.empty() ? std::string("null") : answer.json) + "}");
    })));

    // run(address): one of the extension's own scripts, fetched and run
    // here as a script of the page's before this returns — what a service
    // worker's importScripts does. What the script throws is thrown on.
    put("run", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const address = internals.to_utf8(js::argument(args, 0));
        if (!address)
            return std::nullopt;
        std::optional<ExtensionContext> const whose = internals.hooks.extension ? internals.hooks.extension() : std::nullopt;
        std::optional<net::Url> const own = whose ? net::parse_url(whose->base_address) : std::nullopt;
        std::optional<net::Url> const url = net::parse_url(*address);
        std::optional<FetchedScript> text;
        if (own && url && url->scheme == own->scheme && url->host == own->host && internals.hooks.fetch_script)
            text = internals.hooks.fetch_script(*url, net::RequestGuard {});
        if (!text)
            return interp.throw_error(js::ErrorType::Error, "Failed to execute 'importScripts': The script at '" + *address + "' failed to load.");
        if (!interp.run_script(text->bytes, url->serialize()).ok)
            return std::nullopt;
        return js::Value::undefined();
    })));
    // With SASHFOLD_EXT_TRACE set, the script tells of every name of the
    // API that was read and is not there, once each: note(text) says it on
    // the error stream, and on the timeline when one is kept; with `true`
    // after the text, on the timeline alone.
    put("trace", js::Value::number(timeline_on() ? std::max(extension_trace(), 1) : extension_trace()));
    put("note", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!text)
            return std::nullopt;
        if (timeline_on()) {
            Realm::Internals& internals = internals_of(interp);
            std::optional<ExtensionContext> const whose = internals.hooks.extension ? internals.hooks.extension() : std::nullopt;
            timeline(whose ? whose->id.substr(0, 12) + (whose->content ? " content" : whose->background ? " background" : " page") : "extension", *text);
        }
        if (extension_trace() > 0 && !interp.to_boolean(js::argument(args, 1)))
            std::cerr << "ext: " << *text << "\n";
        return js::Value::undefined();
    })));
    // shadowRoot(element): the element's shadow tree whether it was made
    // open or closed, as this world sees it; null for an element with none,
    // and for what is no element. For an extension's own scripts, which
    // both browsers let look inside (dom.openOrClosedShadowRoot).
    put("shadowRoot", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        NodeWrapper* const wrapper = internals.wrapper_of(js::argument(args, 0));
        if (!wrapper || !wrapper->node().is_element())
            return js::Value::null();
        dom::ShadowRoot* const shadow = static_cast<dom::Element&>(wrapper->node()).shadow_root();
        return shadow ? js::Value::object(internals.wrap(*shadow)) : js::Value::null();
    })));
    // What Firefox's page-access helpers are made of (wrappedJSObject,
    // cloneInto, exportFunction): the page's own objects, handed to the
    // script of the API alone, which lets a content script at them only
    // through proxies of its own (Extension.js, "The page's own objects").
    if (context->content && in.world_of != nullptr) {
        // pageWindow(): the page's window, as the page's scripts have it.
        put("pageWindow", js::Value::object(interpreter.new_native("", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            return js::Value::object(internals_of(interp).main_world().window_proxy());
        })));
        // toPage(value), toOwn(value): a node, an event or a window as the
        // page has it, or as this world has it; any other value, itself.
        put("toPage", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            return internals_of(interp).main_world().to_world(js::argument(args, 0));
        })));
        put("toOwn", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            return internals_of(interp).to_world(js::argument(args, 0));
        })));
        // kindOf(value): "array", "object" for a plain one, "proxy" or "other",
        // found out without a proxy's handler hearing of it.
        put("kindOf", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            js::Value const value = js::argument(args, 0);
            std::string_view kind = "other";
            if (value.is_object() && !as_window_proxy(value)) {
                js::Object::Class const own = value.as_object()->class_id();
                if (own == js::Object::Class::Proxy)
                    kind = "proxy";
                else if (own == js::Object::Class::Array)
                    kind = "array";
                else if (own == js::Object::Class::Object && !js::Interpreter::is_callable(value))
                    kind = "object";
            }
            return internals_of(interp).string(kind);
        })));
        // cloneToPage(value): a structured clone made of the page's objects.
        put("cloneToPage", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            js::Interpreter::Roots const kept(interp);
            std::shared_ptr<SerializedMessage const> const held = structured_serialize(internals, js::argument(args, 0), {});
            if (!held)
                return std::nullopt;
            std::optional<Deserialized> const made = structured_deserialize(internals.main_world(), *held);
            return made ? Native(made->value) : std::nullopt;
        })));
        // newInPage(array): an empty array, or an empty object, of the page's.
        put("newInPage", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            js::Interpreter::RealmScope const there(interp, internals_of(interp).main_world().realm_record);
            if (interp.to_boolean(js::argument(args, 0)))
                return js::Value::object(interp.new_array());
            return js::Value::object(interp.new_object());
        })));
        // functionInPage(function, length): a function of the page's that
        // calls this one with what it was called on and a list of what it
        // was called with. What this one throws the page is not shown: it
        // gets an error of its own, unless the thing thrown is no object.
        put("functionInPage", js::Value::object(interpreter.new_native("", 2, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            js::Value const length = js::argument(args, 1);
            js::Interpreter::RealmScope const there(interp, internals_of(interp).main_world().realm_record);
            js::ClosureFunction* const made = interp.new_closure("", length.is_number() ? static_cast<int>(std::fmin(std::fmax(length.as_number(), 0.0), 65535.0)) : 0, { js::argument(args, 0) },
                [](js::Interpreter& called, js::ClosureFunction& self, js::Value const& on, std::span<js::Value const> with) -> std::optional<js::Value> {
                    // (The realms by the functions, which keep them: the page
                    // may hold this one after the world it is from has ended.)
                    js::RealmRecord* const page = self.realm();
                    js::RealmRecord* const here = static_cast<js::Function*>(self.slot(0).as_object())->realm();
                    js::Interpreter::Roots const held(called);
                    std::optional<js::Value> answer;
                    js::Value thrown = js::Value::undefined();
                    {
                        js::Interpreter::RealmScope const at_home(called, here);
                        js::Value const handed[] = { on, called.root(js::Value::object(called.new_array(with))) };
                        answer = called.call(self.slot(0), js::Value::undefined(), handed);
                        if (answer)
                            return answer;
                        if (called.terminated() || called.out_of_memory())
                            return std::nullopt;
                        thrown = called.root(called.take_exception());
                    }
                    js::Interpreter::RealmScope const back(called, page);
                    if (!thrown.is_object())
                        return called.throw_value(thrown);
                    return called.throw_error(js::ErrorType::Error, "An exception was thrown");
                });
            return js::Value::object(made);
        })));
    }
    // clone(value): the value as a structured clone, in base64; what cannot
    // be cloned is thrown as structuredClone throws it. unclone(text): the
    // value again, made in this realm.
    put("clone", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::shared_ptr<SerializedMessage const> const held = structured_serialize(internals, js::argument(args, 0), {});
        if (!held)
            return std::nullopt;
        return internals.string(base64_encode(serialized_to_bytes(*held)));
    })));
    put("unclone", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        js::Interpreter::Roots const kept(interp);
        std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
        if (!text)
            return std::nullopt;
        std::optional<std::vector<std::uint8_t>> const bytes = base64_decode(*text);
        std::shared_ptr<SerializedMessage const> const held = bytes ? serialized_from_bytes(*bytes) : nullptr;
        if (!held)
            return internals.throw_dom_exception("DataCloneError", "Could not deserialize message.");
        std::optional<Deserialized> const made = structured_deserialize(internals, *held);
        return made ? Native(made->value) : std::nullopt;
    })));
    put("background", js::Value::boolean(context->background));
    put("testing", js::Value::boolean(context->testing));
    // frameOf(target): [number, document name] of the frame that a window or
    // an element holding one is; nothing for any other value.
    put("frameOf", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        js::Value const target = js::argument(args, 0);
        dom::Element const* holder = nullptr;
        bool there = true;
        if (WindowProxyObject* const proxy = as_window_proxy(target)) {
            if (proxy->record().host_defined == nullptr) {
                there = false;
            } else {
                Realm::Internals const& window = proxy->internals();
                holder = window.frame_element;
                there = holder == nullptr || holder->is_connected();
            }
        } else if (NodeWrapper* const wrapper = internals.wrapper_of(target); wrapper != nullptr && wrapper->node().is_element()) {
            auto const& element = static_cast<dom::Element const&>(wrapper->node());
            if (!element.is_html("iframe") && !element.is_html("frame") && !element.is_html("embed") && !element.is_html("object"))
                return js::Value::undefined();
            holder = &element;
            there = element.is_connected();
        } else {
            return js::Value::undefined();
        }
        std::pair<std::int64_t, std::string> frame { -1, {} };
        if (there && internals.hooks.extension_frame)
            frame = internals.hooks.extension_frame(holder);
        js::Interpreter::Roots const kept(interp);
        js::Value const parts[] = { js::Value::number(static_cast<double>(frame.first)), interp.root(internals.string(frame.second)) };
        return js::Value::object(interp.new_array(parts));
    })));
    // act(): the reader has just acted on this page, as the test API has it.
    put("act", js::Value::object(interpreter.new_native("", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        internals_of(interp).realm.reader_acted();
        return js::Value::undefined();
    })));
    put("content", js::Value::boolean(context->content));
    put("serviceWorker", js::Value::boolean(context->service_worker));
    if (!context->content && !context->user_script)
        add_extension_posts(interpreter, *bridge);
    put("userScript", js::Value::boolean(context->user_script));
    put("alone", js::Value::boolean(context->alone));
    // hearUserScripts(function): what hears of each user script that is about
    // to run over this document (Realm::before_user_script). openWorld(value):
    // what it is handed of this world, where this is a user script's.
    put("hearUserScripts", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        internals_of(interp).window_values[std::string(user_scripts_name)] = js::argument(args, 0);
        return js::Value::undefined();
    })));
    put("openWorld", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        internals_of(interp).window_values[std::string(user_world_name)] = js::argument(args, 0);
        return js::Value::undefined();
    })));
    put("view", in.string(context->view));
    put("tab", js::Value::number(static_cast<double>(context->tab)));
    // listen(function): the function the host's events are handed to, each
    // as its JSON text (Realm::extension_event).
    put("listen", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        internals_of(interp).window_values[std::string(dispatch_name)] = js::argument(args, 0);
        return js::Value::undefined();
    })));

    js::Value const arguments[] = { js::Value::object(interpreter.global()), js::Value::object(bridge) };
    if (!interpreter.call(outcome.value, js::Value::undefined(), arguments))
        std::cerr << "extension api: it did not install: " << interpreter.describe(interpreter.take_exception()) << "\n";
}

void install_own_page(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Interpreter::RealmScope const inside(interpreter, in.realm_record);
    js::Interpreter::Roots const roots(interpreter);
    js::Value const request = interpreter.root(js::Value::object(interpreter.new_native("sashfoldPage", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const query = internals.to_utf8(js::argument(args, 0));
        if (!query)
            return std::nullopt;
        if (!internals.hooks.own_page_request)
            return js::Value::undefined();
        return internals.string(internals.hooks.own_page_request(*query));
    })));
    interpreter.global()->put(interpreter.key("sashfoldPage"), request, js::builtin_attributes);
}

void Realm::extension_event(std::string_view json)
{
    Internals& in = *m_internals;
    auto const found = in.window_values.find(std::string(dispatch_name));
    if (found == in.window_values.end() || !js::Interpreter::is_callable(found->second))
        return;
    if (extension_trace() >= 2)
        std::cerr << "ext event: " << json.substr(0, 200) << "\n";
    Internals::Entry const entry(in);
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    js::Value const dispatch = interp.root(found->second);
    js::Value const arguments[] = { interp.root(in.string(json)) };
    in.call_reporting(dispatch, js::Value::undefined(), arguments, "extension event");
}

void Realm::before_user_script(Realm& user, std::string_view metadata)
{
    Internals& in = *m_internals;
    auto const hears = in.window_values.find(std::string(user_scripts_name));
    auto const world = user.m_internals->window_values.find(std::string(user_world_name));
    if (hears == in.window_values.end() || !js::Interpreter::is_callable(hears->second) || world == user.m_internals->window_values.end())
        return;
    Internals::Entry const entry(in);
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    js::Value const listener = interp.root(hears->second);
    js::Value const arguments[] = { interp.root(in.string(metadata)), interp.root(world->second) };
    in.call_reporting(listener, js::Value::undefined(), arguments, "extension event");
}

namespace {

// What a script's value is to an extension of Chrome's: its plain data. A
// function, a symbol and undefined are nothing (null in an array); an object
// of the page's own making (a node, the window) is an empty object, as is a
// Date or a Map; what holds itself is null where it does.
class PlainData {
public:
    explicit PlainData(Realm::Internals& in)
        : m_in(in)
        , m_interp(in.interpreter)
    {
    }

    // False when the value is nothing at all.
    bool write(js::Value const& value, std::string& out)
    {
        using Class = js::Object::Class;
        if (value.is_null()) {
            out += "null";
            return true;
        }
        if (value.is_boolean()) {
            out += value.as_boolean() ? "true" : "false";
            return true;
        }
        if (value.is_number()) {
            out += std::isfinite(value.as_number()) ? m_in.to_utf8(value).value_or("null") : "null";
            return true;
        }
        if (value.is_string()) {
            out += json_text(m_in.to_utf8(value).value_or(""));
            return true;
        }
        if (!value.is_object() || js::Interpreter::is_callable(value))
            return false;
        js::Object& object = *value.as_object();
        if (m_inside.size() >= 100 || std::find(m_inside.begin(), m_inside.end(), &object) != m_inside.end()) {
            out += "null";
            return true;
        }
        Class const kind = object.class_id();
        if (kind == Class::Host || kind == Class::Global || as_location(value) || dynamic_cast<PlainPlatformObject const*>(&object) != nullptr) {
            out += "{}";
            return true;
        }
        m_inside.push_back(&object);
        js::Interpreter::Roots const roots(m_interp);
        if (kind == Class::Array) {
            out += "[";
            std::uint32_t const length = static_cast<js::ArrayObject const&>(object).length();
            for (std::uint32_t i = 0; i < length; ++i) {
                if (i > 0)
                    out += ",";
                if (!write(read(object, m_interp.key(std::to_string(i))), out))
                    out += "null";
            }
            out += "]";
        } else {
            out += "{";
            bool first = true;
            std::optional<std::vector<js::PropertyKey>> const keys = m_interp.own_keys(object);
            if (!keys)
                m_interp.clear_exception();
            for (js::PropertyKey const& key : keys.value_or(std::vector<js::PropertyKey> {})) {
                if (key.is_symbol())
                    continue;
                std::optional<std::optional<js::PropertyDescriptor>> const property = m_interp.get_own_property(object, key);
                if (!property)
                    m_interp.clear_exception();
                if (!property || !*property || !(*property)->enumerable.value_or(false))
                    continue;
                std::string held;
                if (!write(read(object, key), held))
                    continue;
                out += (first ? "" : ",") + json_text(key.is_index() ? std::to_string(key.as_index()) : m_in.to_utf8(js::Value::string(key.as_atom())).value_or("")) + ":" + held;
                first = false;
            }
            out += "}";
        }
        m_inside.pop_back();
        return true;
    }

private:
    js::Value read(js::Object& object, js::PropertyKey const& key)
    {
        std::optional<js::Value> const value = m_interp.get(object, key);
        if (!value) {
            m_interp.clear_exception();
            return js::Value::null();
        }
        return m_interp.root(*value);
    }

    Realm::Internals& m_in;
    js::Interpreter& m_interp;
    std::vector<js::Object const*> m_inside;
};

// What an error says: its message, or for anything else thrown, itself.
std::string words_of(Realm::Internals& in, js::Value const& thrown)
{
    if (thrown.is_object()) {
        std::optional<js::Value> const message = in.interpreter.get(thrown, "message");
        if (!message)
            in.interpreter.clear_exception();
        else if (message->is_string())
            return in.to_utf8(*message).value_or("");
    }
    return in.interpreter.describe(thrown);
}

using InjectionDone = std::function<void(std::string const& result, std::string const& error)>;

void hand_over(Realm::Internals& in, js::Value const& value, bool cloned, std::string const& name, InjectionDone const& done)
{
    if (!cloned) {
        std::string text;
        done(PlainData(in).write(value, text) ? text : "null", {});
        return;
    }
    std::shared_ptr<SerializedMessage const> const held = structured_serialize(in, value, {});
    if (!held) {
        in.interpreter.clear_exception();
        done({}, "Script '" + name + "' result is non-structured-clonable data");
        return;
    }
    done(json_text(base64_encode(serialized_to_bytes(*held))), {});
}

}

void Realm::run_injected(std::vector<InjectedScript> const& scripts, bool cloned, bool wait, InjectionDone done)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    Internals::Entry const entry(in);
    js::Value value = js::Value::undefined();
    for (InjectedScript const& script : scripts) {
        js::Outcome const outcome = interp.run_script(script.source, script.name);
        value = interp.root(outcome.value);
        if (outcome.ok)
            continue;
        if (interp.terminated() || interp.out_of_memory()) {
            done(cloned ? std::string() : std::string("null"), cloned ? "The script was stopped." : "");
            return;
        }
        if (cloned) {
            done({}, words_of(in, value));
            return;
        }
        in.report_uncaught(value, script.name);
        value = js::Value::undefined();
    }
    std::string const name = scripts.empty() ? std::string() : scripts.back().name;
    if (!wait || !value.is_object() || value.as_object()->class_id() != js::Object::Class::Promise) {
        hand_over(in, value, cloned, name, done);
        return;
    }
    js::ClosureFunction* const kept = interp.new_closure("", 1, {},
        [&in, cloned, name, done](js::Interpreter&, js::ClosureFunction&, js::Value const&, std::span<js::Value const> arguments) -> std::optional<js::Value> {
            hand_over(in, js::argument(arguments, 0), cloned, name, done);
            return js::Value::undefined();
        });
    interp.root(js::Value::object(kept));
    js::ClosureFunction* const broken = interp.new_closure("", 1, {},
        [&in, cloned, done](js::Interpreter&, js::ClosureFunction&, js::Value const&, std::span<js::Value const> arguments) -> std::optional<js::Value> {
            done(cloned ? std::string() : std::string("null"), cloned ? words_of(in, js::argument(arguments, 0)) : std::string());
            return js::Value::undefined();
        });
    interp.root(js::Value::object(broken));
    js::Value const arguments[2] = { js::Value::object(kept), js::Value::object(broken) };
    if (!interp.invoke(value, interp.key("then"), arguments)) {
        interp.clear_exception();
        hand_over(in, js::Value::undefined(), cloned, name, done);
    }
}

}
