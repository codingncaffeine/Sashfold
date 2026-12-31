#include "bindings/Internal.h"

// DOMStringList (HTML §2.7.6): a list of strings that does not change, which
// IndexedDB's stores and indices are named by and a Location's ancestor
// origins are given as.

#include "js/Object.h"

#include <algorithm>
#include <cmath>

namespace sashfold::bindings {

namespace {

class StringListObject final : public js::Object {
public:
    StringListObject(js::Object* prototype, std::vector<std::u16string> the_items)
        : Object(prototype, Class::Host)
        , items(std::move(the_items))
    {
    }
    std::vector<std::u16string> items;
};

StringListObject* this_list(js::Interpreter& interp, js::Value const& this_value)
{
    auto* const list = this_value.is_object() ? dynamic_cast<StringListObject*>(this_value.as_object()) : nullptr;
    if (list == nullptr)
        interp.throw_type_error("Illegal invocation");
    return list;
}

js::Value text_value(js::Interpreter& interp, std::u16string const& text) { return js::Value::string(interp.heap().allocate<js::JsString>(text)); }

} // namespace

js::Value string_list(Realm::Internals& in, std::vector<std::u16string> items)
{
    install_dom_string_list(in);
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    auto* list = interp.heap().allocate<StringListObject>(in.prototype("DOMStringList"), items);
    interp.root(js::Value::object(list));
    for (std::size_t i = 0; i < items.size(); ++i)
        list->put(js::PropertyKey::index(static_cast<std::uint32_t>(i)), text_value(interp, items[i]), js::Enumerable);
    return js::Value::object(list);
}

void install_dom_string_list(Realm::Internals& in)
{
    if (in.prototype("DOMStringList") != nullptr)
        return;
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    js::Object* list = define_interface(in, "DOMStringList", nullptr);
    define_getter(in, *list, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        StringListObject const* const found = this_list(interp, this_value);
        if (!found)
            return std::nullopt;
        return js::Value::number(static_cast<double>(found->items.size()));
    });
    define_operation(interpreter, *list, "item", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        StringListObject const* const found = this_list(interp, this_value);
        if (!found)
            return std::nullopt;
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        std::uint32_t const at = to_unsigned_long(*index);
        if (at >= found->items.size())
            return js::Value::null();
        return text_value(interp, found->items[at]);
    });
    define_operation(interpreter, *list, "contains", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        StringListObject const* const found = this_list(interp, this_value);
        if (!found)
            return std::nullopt;
        std::optional<js::JsString*> const text = interp.to_string(js::argument(args, 0));
        if (!text)
            return std::nullopt;
        return js::Value::boolean(std::find(found->items.begin(), found->items.end(), (*text)->data()) != found->items.end());
    });
    list->put(js::PropertyKey::symbol(interpreter.atoms().symbol_iterator),
        *interpreter.get(js::Value::object(interpreter.intrinsics().array_prototype), js::PropertyKey::symbol(interpreter.atoms().symbol_iterator)),
        js::builtin_attributes);
}

}
