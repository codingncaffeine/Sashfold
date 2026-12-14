#include "bindings/Internal.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The Clipboard API: navigator.clipboard and ClipboardItem. A page writes
// text, markup or a picture while the reader is acting on it, as every
// engine lets it; what the clipboard holds is never handed to a script that
// asks, which is told NotAllowedError as if the reader had said no: a page
// gets it from the reader's own paste.

namespace sashfold::bindings {

namespace {

Native refuse(Realm::Internals& in, std::string_view name, std::string_view message)
{
    return rejected_promise(in.interpreter, dom_exception_value(in, name, message));
}

Native refuse_type(Realm::Internals& in, std::string_view message)
{
    in.interpreter.throw_type_error(message);
    return rejected_promise(in.interpreter, in.interpreter.take_exception());
}

bool may_write(Realm::Internals& in)
{
    return in.hooks.write_clipboard && (!in.hooks.user_activation || in.hooks.user_activation());
}

constexpr std::string_view writable_types[] = { "text/plain", "text/html", "image/png" };

bool writable(std::string_view type)
{
    return std::find(std::begin(writable_types), std::end(writable_types), type) != std::end(writable_types);
}

// ClipboardItem (§6): what each type is given as — a string or a Blob, or
// a promise of one.
class ClipboardItemObject final : public js::Object {
public:
    explicit ClipboardItemObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    std::vector<std::pair<std::string, js::Value>> given;
    std::string presentation = "unspecified";
    js::Value types; // a frozen array
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        for (auto const& [type, value] : given)
            tracer.visit(value);
        tracer.visit(types);
    }
};

std::optional<ClipboardItemObject*> this_item(js::Interpreter& interp, js::Value const& value)
{
    if (value.is_object()) {
        if (auto* const item = dynamic_cast<ClipboardItemObject*>(value.as_object()))
            return item;
    }
    return interp.throw_type_error("Illegal invocation");
}

Native construct_item(js::Interpreter& interp, Args args, js::Object*)
{
    Realm::Internals& in = internals_of(interp);
    js::Value const items = js::argument(args, 0);
    if (!items.is_object())
        return interp.throw_type_error("Failed to construct 'ClipboardItem': The provided value is not of type 'record<DOMString, ClipboardItemData>'.");
    js::Interpreter::Roots const roots(interp);
    auto* const item = interp.heap().allocate<ClipboardItemObject>(in.prototype("ClipboardItem"));
    interp.root(js::Value::object(item));
    std::vector<js::Value> names;
    for (js::PropertyKey const& key : items.as_object()->own_keys()) {
        if (key.is_symbol())
            continue;
        js::Value const name = js::key_to_value(interp, key);
        interp.root(name);
        std::optional<std::string> const type = in.to_utf8(name);
        std::optional<js::Value> const value = interp.get(*items.as_object(), key);
        if (!type || !value)
            return std::nullopt;
        item->given.emplace_back(*type, *value);
        names.push_back(name);
    }
    if (item->given.empty())
        return interp.throw_type_error("Failed to construct 'ClipboardItem': Empty dictionary argument.");
    if (js::Value const options = js::argument(args, 1); options.is_object()) {
        std::optional<js::Value> const style = interp.get(*options.as_object(), interp.key("presentationStyle"));
        if (!style)
            return std::nullopt;
        if (!style->is_undefined()) {
            std::optional<std::string> const text = in.to_utf8(*style);
            if (!text)
                return std::nullopt;
            if (*text != "unspecified" && *text != "inline" && *text != "attachment")
                return interp.throw_type_error("Failed to construct 'ClipboardItem': The provided value '" + *text + "' is not a valid enum value of type PresentationStyle.");
            item->presentation = *text;
        }
    }
    js::ArrayObject* const types = interp.new_array(names);
    item->types = js::Value::object(types);
    if (!js::set_integrity_level(interp, *types, true))
        return std::nullopt;
    return js::Value::object(item);
}

// A write under way: what is still to come, and what has.
class WriteObject final : public js::Object {
public:
    WriteObject()
        : Object(nullptr, Class::Host)
    {
    }
    Realm::ClipboardItems content;
    std::size_t waiting = 0;
    bool settled = false;
    js::Value resolve;
    js::Value reject;
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(resolve);
        tracer.visit(reject);
    }
};

void settle(js::Interpreter& interp, WriteObject& write, js::Value const& with, js::Value const& value)
{
    if (write.settled)
        return;
    write.settled = true;
    js::Value const given[1] = { value };
    interp.call(with, js::Value::undefined(), given);
}

Native write_items(js::Interpreter& interp, js::Value const&, Args args)
{
    Realm::Internals& in = internals_of(interp);
    js::Interpreter::Roots const roots(interp);
    std::optional<std::vector<js::Value>> const items = interp.iterable_to_list(js::argument(args, 0));
    if (!items)
        return rejected_promise(interp, interp.take_exception());
    if (!may_write(in))
        return refuse(in, "NotAllowedError", "Failed to execute 'write' on 'Clipboard': Write permission denied.");
    if (items->empty())
        return resolved_promise(interp, js::Value::undefined());
    if (items->size() > 1)
        return refuse(in, "NotAllowedError", "Failed to execute 'write' on 'Clipboard': Support for multiple ClipboardItems is not implemented.");
    std::optional<ClipboardItemObject*> const item = this_item(interp, items->front());
    if (!item) {
        interp.take_exception();
        return refuse_type(in, "Failed to execute 'write' on 'Clipboard': The provided value is not of type 'ClipboardItem'.");
    }
    for (auto const& [type, value] : (*item)->given) {
        if (!writable(type))
            return refuse(in, "NotAllowedError", "Failed to execute 'write' on 'Clipboard': Type " + type + " not supported on write.");
    }
    std::optional<js::PromiseCapability> const capability = js::new_promise_capability(interp, js::Value::object(interp.intrinsics().promise_constructor));
    if (!capability)
        return std::nullopt;
    interp.root(capability->promise);
    auto* const write = interp.heap().allocate<WriteObject>();
    interp.root(js::Value::object(write));
    write->resolve = capability->resolve;
    write->reject = capability->reject;
    write->waiting = (*item)->given.size();
    for (std::size_t i = 0; i < (*item)->given.size(); ++i) {
        std::optional<js::Value> const promise = js::promise_resolve(interp, js::Value::object(interp.intrinsics().promise_constructor), (*item)->given[i].second);
        if (!promise) {
            settle(interp, *write, write->reject, interp.take_exception());
            break;
        }
        interp.root(*promise);
        js::ClosureFunction* const came = interp.new_closure("", 1, { js::Value::object(write), js::Value::object(*item), js::Value::number(static_cast<double>(i)) },
            [](js::Interpreter& inner, js::ClosureFunction& self, js::Value const&, Args arguments) -> Native {
                Realm::Internals& internals = internals_of(inner);
                auto& the_write = *static_cast<WriteObject*>(self.slot(0).as_object());
                std::string const& type = static_cast<ClipboardItemObject*>(self.slot(1).as_object())->given[static_cast<std::size_t>(self.slot(2).as_number())].first;
                js::Value const value = js::argument(arguments, 0);
                std::string bytes;
                if (auto* const blob = value.is_object() ? dynamic_cast<BlobObject*>(value.as_object()) : nullptr) {
                    if (type == "image/png")
                        the_write.content.png = blob->bytes();
                    bytes.assign(blob->bytes().begin(), blob->bytes().end());
                } else if (type == "image/png") {
                    settle(inner, the_write, the_write.reject, dom_exception_value(internals, "DataError", "Failed to write to the clipboard: a picture is given as a Blob."));
                    return js::Value::undefined();
                } else {
                    std::optional<std::string> const text = internals.to_utf8(value);
                    if (!text) {
                        settle(inner, the_write, the_write.reject, inner.take_exception());
                        return js::Value::undefined();
                    }
                    bytes = *text;
                }
                if (type == "text/plain")
                    the_write.content.text = std::move(bytes);
                else if (type == "text/html")
                    the_write.content.html = std::move(bytes);
                if (--the_write.waiting == 0 && !the_write.settled) {
                    internals.hooks.write_clipboard(the_write.content);
                    settle(inner, the_write, the_write.resolve, js::Value::undefined());
                }
                return js::Value::undefined();
            });
        interp.root(js::Value::object(came));
        js::ClosureFunction* const failed = interp.new_closure("", 1, { js::Value::object(write) },
            [](js::Interpreter& inner, js::ClosureFunction& self, js::Value const&, Args arguments) -> Native {
                auto& the_write = *static_cast<WriteObject*>(self.slot(0).as_object());
                settle(inner, the_write, the_write.reject, js::argument(arguments, 0));
                return js::Value::undefined();
            });
        interp.root(js::Value::object(failed));
        js::perform_then(interp, *static_cast<js::PromiseObject*>(promise->as_object()), js::Value::object(came), js::Value::object(failed), std::nullopt);
    }
    return capability->promise;
}

}

void install_clipboard(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* const clipboard = define_interface(in, "Clipboard", in.prototype("EventTarget"));
    define_promise_operation(interpreter, *clipboard, "writeText", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        if (args.empty())
            return refuse_type(internals, "Failed to execute 'writeText' on 'Clipboard': 1 argument required, but only 0 present.");
        std::optional<std::string> text = internals.to_utf8(args[0]);
        if (!text)
            return rejected_promise(interp, interp.take_exception());
        if (!may_write(internals))
            return refuse(internals, "NotAllowedError", "Failed to execute 'writeText' on 'Clipboard': Write permission denied.");
        Realm::ClipboardItems content;
        content.text = std::move(*text);
        internals.hooks.write_clipboard(content);
        return resolved_promise(interp, js::Value::undefined());
    });
    define_promise_operation(interpreter, *clipboard, "write", 1, write_items);
    for (std::string_view const name : { "readText", "read" }) {
        define_promise_operation(interpreter, *clipboard, name, 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            return refuse(internals_of(interp), "NotAllowedError", "Read permission denied.");
        });
    }

    js::Object* const item = define_interface(in, "ClipboardItem", nullptr, construct_item, 1);
    define_getter(in, *item, "types", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<ClipboardItemObject*> const self = this_item(interp, this_value);
        return self ? Native((*self)->types) : std::nullopt;
    });
    define_getter(in, *item, "presentationStyle", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<ClipboardItemObject*> const self = this_item(interp, this_value);
        return self ? Native(internals_of(interp).string((*self)->presentation)) : std::nullopt;
    });
    define_promise_operation(interpreter, *item, "getType", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<ClipboardItemObject*> const self = this_item(interp, this_value);
        if (!self)
            return rejected_promise(interp, interp.take_exception());
        std::optional<std::string> const type = internals.to_utf8(js::argument(args, 0));
        if (!type)
            return rejected_promise(interp, interp.take_exception());
        for (auto const& [name, value] : (*self)->given) {
            if (name != *type)
                continue;
            js::Interpreter::Roots const roots(interp);
            std::optional<js::Value> const promise = js::promise_resolve(interp, js::Value::object(interp.intrinsics().promise_constructor), value);
            std::optional<js::PromiseCapability> const capability
                = promise ? js::new_promise_capability(interp, js::Value::object(interp.intrinsics().promise_constructor)) : std::nullopt;
            if (!capability)
                return std::nullopt;
            interp.root(*promise);
            interp.root(capability->promise);
            // A string is answered as a Blob of its type.
            js::ClosureFunction* const as_blob = interp.new_closure("", 1, { internals.string(*type) },
                [](js::Interpreter& inner, js::ClosureFunction& closure, js::Value const&, Args arguments) -> Native {
                    js::Value const given = js::argument(arguments, 0);
                    if (given.is_object() && dynamic_cast<BlobObject*>(given.as_object()))
                        return given;
                    Realm::Internals& realm = internals_of(inner);
                    std::optional<std::string> const text = realm.to_utf8(given);
                    std::optional<std::string> const of_type = text ? realm.to_utf8(closure.slot(0)) : std::nullopt;
                    if (!of_type)
                        return std::nullopt;
                    return js::Value::object(new_blob(realm, std::vector<std::uint8_t>(text->begin(), text->end()), *of_type));
                });
            interp.root(js::Value::object(as_blob));
            js::perform_then(interp, *static_cast<js::PromiseObject*>(promise->as_object()), js::Value::object(as_blob), js::Value::undefined(), capability);
            return capability->promise;
        }
        return refuse(internals, "NotFoundError", "Failed to execute 'getType' on 'ClipboardItem': The type was not found");
    });
    if (std::optional<js::Value> const constructor = item->get(interpreter, interpreter.key("constructor"), js::Value::object(item)); constructor && constructor->is_object()) {
        define_operation(interpreter, *constructor->as_object(), "supports", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            std::optional<std::string> const type = internals_of(interp).to_utf8(js::argument(args, 0));
            return type ? Native(js::Value::boolean(writable(*type))) : std::nullopt;
        });
    }
}

}
