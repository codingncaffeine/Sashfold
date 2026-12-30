#include "bindings/ExtensionSource.h"
#include "bindings/Internal.h"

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
        std::optional<std::string> text;
        if (own && url && url->scheme == own->scheme && url->host == own->host && internals.hooks.fetch_script)
            text = internals.hooks.fetch_script(*url, net::RequestGuard {});
        if (!text)
            return interp.throw_error(js::ErrorType::Error, "Failed to execute 'importScripts': The script at '" + *address + "' failed to load.");
        if (!interp.run_script(*text, url->serialize()).ok)
            return std::nullopt;
        return js::Value::undefined();
    })));
    // With SASHFOLD_EXT_TRACE set, the script tells of every name of the
    // API that was read and is not there, once each: note(text) says it on
    // the error stream.
    put("trace", js::Value::number(extension_trace()));
    put("note", js::Value::object(interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!text)
            return std::nullopt;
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
    put("background", js::Value::boolean(context->background));
    put("content", js::Value::boolean(context->content));
    put("serviceWorker", js::Value::boolean(context->service_worker));
    put("userScript", js::Value::boolean(context->user_script));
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

}
