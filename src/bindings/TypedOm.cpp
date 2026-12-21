// The numbers of the CSS Typed OM a script meets (css-typed-om-1 §4.3):
// CSSStyleValue, CSSNumericValue and CSSUnitValue, which CSS.px() and the
// rest make and what a progress-based animation's times are given in.

#include "bindings/Internal.h"

#include "css/Easing.h"

#include <algorithm>
#include <cmath>

namespace sashfold::bindings {

namespace {

class UnitValueObject final : public js::Object {
public:
    UnitValueObject(js::Object* prototype, double the_value, std::string the_unit)
        : Object(prototype, Class::Host)
        , value(the_value)
        , unit(std::move(the_unit))
    {
    }
    double value;
    std::string unit;
};

constexpr std::string_view units[] = { "number", "percent", "em", "ex", "ch", "ic", "rem", "lh", "rlh", "vw", "vh", "vi", "vb", "vmin", "vmax",
    "svw", "svh", "svi", "svb", "svmin", "svmax", "lvw", "lvh", "lvi", "lvb", "lvmin", "lvmax", "dvw", "dvh", "dvi", "dvb", "dvmin", "dvmax",
    "cqw", "cqh", "cqi", "cqb", "cqmin", "cqmax", "cm", "mm", "q", "in", "pt", "pc", "px", "deg", "grad", "rad", "turn", "s", "ms", "hz",
    "khz", "dpi", "dpcm", "dppx", "fr" };

std::optional<std::string> known_unit(std::string text)
{
    for (char& c : text)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    if (std::find(std::begin(units), std::end(units), text) == std::end(units))
        return std::nullopt;
    return text;
}

UnitValueObject* this_unit(js::Value const& value)
{
    return value.is_object() ? dynamic_cast<UnitValueObject*>(value.as_object()) : nullptr;
}

}

js::Value make_unit_value(Realm::Internals& in, double value, std::string unit)
{
    return js::Value::object(in.interpreter.heap().allocate<UnitValueObject>(in.prototype("CSSUnitValue"), value, std::move(unit)));
}

std::optional<std::pair<double, std::string>> unit_value_of(js::Value const& value)
{
    if (UnitValueObject const* const object = this_unit(value))
        return std::pair { object->value, object->unit };
    return std::nullopt;
}

void install_typed_om(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* style_value = define_interface(in, "CSSStyleValue", nullptr);
    js::Object* numeric = define_interface(in, "CSSNumericValue", style_value);
    js::Object* unit_value = define_interface(in, "CSSUnitValue", numeric, [](js::Interpreter& interp, Args args, js::Object*) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<double> const number = interp.to_number(js::argument(args, 0));
        if (!number)
            return std::nullopt;
        std::optional<std::string> const text = internals.to_utf8(js::argument(args, 1));
        if (!text)
            return std::nullopt;
        std::optional<std::string> const unit = known_unit(*text);
        if (!unit)
            return interp.throw_type_error("Failed to construct 'CSSUnitValue': Invalid unit: " + *text);
        return make_unit_value(internals, *number, *unit);
    }, 2);
    define_getter(in, *unit_value, "value",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            UnitValueObject* const object = this_unit(this_value);
            if (!object)
                return interp.throw_type_error("Illegal invocation");
            return js::Value::number(object->value);
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            UnitValueObject* const object = this_unit(this_value);
            if (!object)
                return interp.throw_type_error("Illegal invocation");
            std::optional<double> const number = interp.to_number(js::argument(args, 0));
            if (!number)
                return std::nullopt;
            object->value = *number;
            return js::Value::undefined();
        });
    define_getter(in, *unit_value, "unit", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        UnitValueObject* const object = this_unit(this_value);
        if (!object)
            return interp.throw_type_error("Illegal invocation");
        return internals_of(interp).string(object->unit);
    });
    define_operation(interpreter, *style_value, "toString", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        UnitValueObject* const object = this_unit(this_value);
        if (!object)
            return interp.throw_type_error("Illegal invocation");
        std::string const unit = object->unit == "percent" ? "%" : object->unit == "number" ? "" : object->unit;
        return internals_of(interp).string(css::serialize_css_number(object->value) + unit);
    });
    // CSS.px(), CSS.percent() and the rest (§5.2).
    std::optional<js::Value> const css = interpreter.get(js::Value::object(interpreter.global()), "CSS");
    if (!css || !css->is_object())
        return;
    for (std::string_view const unit : units) {
        std::string const name = unit == "q" ? "Q" : unit == "hz" ? "Hz" : unit == "khz" ? "kHz" : std::string(unit);
        std::string const kept(unit);
        define_operation(interpreter, *css->as_object(), name, 1, [kept](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            std::optional<double> const number = interp.to_number(js::argument(args, 0));
            if (!number)
                return std::nullopt;
            return make_unit_value(internals_of(interp), *number, kept);
        });
    }
}

}
