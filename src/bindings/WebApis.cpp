#include "bindings/Internal.h"
#include "bindings/WebApisSource.h"

#include <iostream>
#include <string>
#include <string_view>

// WebApis.js's place in the engine, as Streams.cpp is Streams.js's: its
// names are on the global (and on Document.prototype) from the start, and
// the first look at any of them runs the script once for the realm.

namespace sashfold::bindings {

namespace {

void load_web_apis(Realm::Internals& in)
{
    if (in.web_apis_loaded)
        return;
    in.web_apis_loaded = true;
    static std::string const source = [] {
        std::string whole;
        for (std::string_view const part : web_apis_source_parts)
            whole += part;
        return whole;
    }();
    js::Interpreter& interpreter = in.interpreter;
    js::Interpreter::RealmScope const inside(interpreter, in.realm_record);
    js::Interpreter::Roots const roots(interpreter);
    js::Outcome const outcome = interpreter.run_script(source, "web-apis", true);
    if (!outcome.ok || !js::Interpreter::is_callable(outcome.value) || in.stream_primordials == nullptr) {
        std::cerr << "web apis: the interfaces did not install: " << interpreter.describe(outcome.value) << "\n";
        if (!outcome.ok)
            interpreter.clear_exception();
        return;
    }
    interpreter.root(outcome.value);
    js::Value const arguments[] = { js::Value::object(interpreter.global()), js::Value::object(in.stream_primordials) };
    if (std::optional<js::Value> const scheduler = interpreter.call(outcome.value, js::Value::undefined(), arguments))
        in.window_values["scheduler"] = *scheduler;
    else
        std::cerr << "web apis: the interfaces did not install: " << interpreter.describe(interpreter.take_exception()) << "\n";
}

js::Value first_look(js::Object& holder, js::PropertyKey const& key, js::RealmRecord& realm)
{
    auto* const host = static_cast<Realm*>(realm.host_defined);
    if (host == nullptr || host->internals().realm_record != &realm)
        return js::Value::undefined();
    load_web_apis(host->internals());
    js::PropertyRef const now = holder.peek_own(key);
    return now != nullptr && now->lazy == js::Property::NotLazy && !now->accessor ? now->value : js::Value::undefined();
}

// A second name of another global, itself perhaps not made yet.
template<auto const& other>
js::Value same_as(js::Object& global, js::PropertyKey const&, js::RealmRecord& realm)
{
    auto* const host = static_cast<Realm*>(realm.host_defined);
    if (host == nullptr)
        return js::Value::undefined();
    js::Interpreter& interpreter = host->internals().interpreter;
    std::optional<js::Value> const value = interpreter.get(global, interpreter.key(other));
    return value ? *value : js::Value::undefined();
}
constexpr std::string_view url_name = "URL";
constexpr std::string_view mutation_observer_name = "MutationObserver";

}

void install_web_apis(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object& global = *interpreter.global();
    js::RealmRecord& realm = *interpreter.current_realm();
    define_getter(in, global, "scheduler", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        load_web_apis(internals);
        return internals.window_values["scheduler"];
    });
    if (!js::lazy_natives()) {
        load_web_apis(in);
        if (in.prototype("Document") != nullptr) {
            global.put(interpreter.key("webkitURL"), same_as<url_name>(global, {}, realm), js::builtin_attributes);
            global.put(interpreter.key("WebKitMutationObserver"), same_as<mutation_observer_name>(global, {}, realm), js::builtin_attributes);
        }
        return;
    }
    for (std::string_view const name : { "Scheduler", "TaskSignal", "TaskController", "TaskPriorityChangeEvent" })
        global.put_lazy_value(interpreter.key(name), first_look, realm, js::builtin_attributes);
    js::Object* const document = in.prototype("Document");
    if (document == nullptr)
        return;
    for (std::string_view const name : { "XPathEvaluator", "XPathExpression", "XPathResult" })
        global.put_lazy_value(interpreter.key(name), first_look, realm, js::builtin_attributes);
    for (std::string_view const name : { "evaluate", "createExpression", "createNSResolver" })
        document->put_lazy_value(interpreter.key(name), first_look, realm, js::builtin_attributes | js::Enumerable);
    global.put_lazy_value(interpreter.key("webkitURL"), same_as<url_name>, realm, js::builtin_attributes);
    global.put_lazy_value(interpreter.key("WebKitMutationObserver"), same_as<mutation_observer_name>, realm, js::builtin_attributes);
}

}
