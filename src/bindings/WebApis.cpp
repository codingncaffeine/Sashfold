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

// What the script needs of the engine that Streams.js does not, kept beside
// the primordials once a page first asks for one of the interfaces.
void keep_xpath_support(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    auto const keep = [&](std::string_view name, js::Object* function) {
        in.stream_primordials->put(interpreter.key(name), js::Value::object(function), js::builtin_attributes);
    };
    // XPath's: the namespace a resolver gives a prefix, null for none. What
    // the resolver throws is reported, and then it has given none.
    keep("resolveNamespace", interpreter.new_native("", 2, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        js::Value const resolver = js::argument(args, 0);
        if (!resolver.is_object())
            return js::Value::null();
        Realm::Internals& internals = internals_of(interp);
        js::Interpreter::Roots const roots(interp);
        interp.root(resolver);
        js::Value const prefix[] = { interp.root(js::argument(args, 1)) };
        std::optional<js::Value> const answer = call_callback_interface(interp, resolver, "lookupNamespaceURI", js::Value::undefined(), prefix);
        if (answer && answer->is_nullish())
            return js::Value::null();
        if (answer) {
            interp.root(*answer);
            js::Interpreter::RealmScope const inside(interp, associated_realm(interp, *resolver.as_object()));
            if (std::optional<js::JsString*> const text = interp.to_string(*answer))
                return js::Value::string(*text);
        }
        if (interp.terminated())
            return std::nullopt;
        js::Value const thrown = interp.root(interp.take_exception());
        internals.report_in_realm_of(resolver, thrown, "namespace resolver");
        return js::Value::null();
    }));
    // And how many changes a document has seen, of its tree, attributes and
    // text: what a result being iterated is held against.
    keep("documentVersion", interpreter.new_native("", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        dom::Node const* const node = internals_of(interp).realm.node_of(js::argument(args, 0));
        if (node == nullptr)
            return js::Value::number(0);
        dom::Document const& document = node->document();
        return js::Value::number(static_cast<double>(document.tree_version() + document.attribute_version() + document.data_version()));
    }));
}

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
    keep_xpath_support(in);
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
