// The numbers of the CSS Typed OM (css-typed-om-1 §4.3): CSSStyleValue,
// CSSNumericValue, CSSUnitValue and the CSSMathValue kinds — what CSS.px()
// and the rest make, what a progress-based animation's times are given in,
// and what a script adds, multiplies, converts and parses numbers with.

#include "bindings/Internal.h"

#include "core/Ascii.h"
#include "css/Easing.h"
#include "css/Parser.h"
#include "css/StyleResolver.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <numbers>

namespace sashfold::bindings {

namespace {

// --- Units and types --------------------------------------------------------------------

// The base types of §4.3.2, in the order type() lists them.
constexpr int k_number = -1;
constexpr int k_length = 0;
constexpr int k_angle = 1;
constexpr int k_time = 2;
constexpr int k_frequency = 3;
constexpr int k_resolution = 4;
constexpr int k_flex = 5;
constexpr int k_percent = 6;
constexpr std::string_view base_names[] = { "length", "angle", "time", "frequency", "resolution", "flex", "percent" };

// A unit, its base type, the canonical unit of its compatible set (itself
// when it converts to nothing else) and how many of those one of it is.
struct Unit {
    std::string_view name;
    int base;
    std::string_view canonical;
    double factor;
};

constexpr double k_cm = 96.0 / 2.54;
constexpr Unit units[] = {
    { "number", k_number, "number", 1 },
    { "percent", k_percent, "percent", 1 },
    { "em", k_length, "em", 1 },
    { "ex", k_length, "ex", 1 },
    { "ch", k_length, "ch", 1 },
    { "ic", k_length, "ic", 1 },
    { "rem", k_length, "rem", 1 },
    { "lh", k_length, "lh", 1 },
    { "rlh", k_length, "rlh", 1 },
    { "vw", k_length, "vw", 1 },
    { "vh", k_length, "vh", 1 },
    { "vi", k_length, "vi", 1 },
    { "vb", k_length, "vb", 1 },
    { "vmin", k_length, "vmin", 1 },
    { "vmax", k_length, "vmax", 1 },
    { "svw", k_length, "svw", 1 },
    { "svh", k_length, "svh", 1 },
    { "svi", k_length, "svi", 1 },
    { "svb", k_length, "svb", 1 },
    { "svmin", k_length, "svmin", 1 },
    { "svmax", k_length, "svmax", 1 },
    { "lvw", k_length, "lvw", 1 },
    { "lvh", k_length, "lvh", 1 },
    { "lvi", k_length, "lvi", 1 },
    { "lvb", k_length, "lvb", 1 },
    { "lvmin", k_length, "lvmin", 1 },
    { "lvmax", k_length, "lvmax", 1 },
    { "dvw", k_length, "dvw", 1 },
    { "dvh", k_length, "dvh", 1 },
    { "dvi", k_length, "dvi", 1 },
    { "dvb", k_length, "dvb", 1 },
    { "dvmin", k_length, "dvmin", 1 },
    { "dvmax", k_length, "dvmax", 1 },
    { "cqw", k_length, "cqw", 1 },
    { "cqh", k_length, "cqh", 1 },
    { "cqi", k_length, "cqi", 1 },
    { "cqb", k_length, "cqb", 1 },
    { "cqmin", k_length, "cqmin", 1 },
    { "cqmax", k_length, "cqmax", 1 },
    { "cm", k_length, "px", k_cm },
    { "mm", k_length, "px", k_cm / 10 },
    { "q", k_length, "px", k_cm / 40 },
    { "in", k_length, "px", 96 },
    { "pt", k_length, "px", 96.0 / 72 },
    { "pc", k_length, "px", 16 },
    { "px", k_length, "px", 1 },
    { "deg", k_angle, "deg", 1 },
    { "grad", k_angle, "deg", 360.0 / 400 },
    { "rad", k_angle, "deg", 180 / std::numbers::pi },
    { "turn", k_angle, "deg", 360 },
    { "s", k_time, "s", 1 },
    { "ms", k_time, "s", 0.001 },
    { "hz", k_frequency, "hz", 1 },
    { "khz", k_frequency, "hz", 1000 },
    { "dpi", k_resolution, "dppx", 1.0 / 96 },
    { "dpcm", k_resolution, "dppx", 2.54 / 96 },
    { "dppx", k_resolution, "dppx", 1 },
    { "fr", k_flex, "fr", 1 },
};

Unit const* unit_named(std::string_view name)
{
    for (Unit const& unit : units) {
        if (unit.name == name)
            return &unit;
    }
    return nullptr;
}

std::optional<std::string> known_unit(std::string text)
{
    for (char& c : text)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    if (!unit_named(text))
        return std::nullopt;
    return text;
}

// A type (§4.3.2): each base type's power, and the percent hint (a base
// type's index, or none).
struct Type {
    std::array<int, 7> power {};
    int hint = -1;
};

Type type_of_unit(Unit const& unit)
{
    Type type;
    if (unit.base != k_number)
        type.power[static_cast<std::size_t>(unit.base)] = 1;
    return type;
}

void apply_hint(Type& type, int hint)
{
    type.power[static_cast<std::size_t>(hint)] += type.power[k_percent];
    type.power[k_percent] = 0;
    type.hint = hint;
}

// The hints of two types brought together; false when they name
// different base types.
bool share_hints(Type& a, Type& b)
{
    if (a.hint >= 0 && b.hint >= 0)
        return a.hint == b.hint;
    if (a.hint >= 0)
        apply_hint(b, a.hint);
    else if (b.hint >= 0)
        apply_hint(a, b.hint);
    return true;
}

// "Add two types".
std::optional<Type> add_types(Type a, Type b)
{
    if (!share_hints(a, b))
        return std::nullopt;
    if (a.power == b.power)
        return a;
    bool const percent = a.power[k_percent] != 0 || b.power[k_percent] != 0;
    bool other = false;
    for (std::size_t i = 0; i < k_percent; ++i)
        other = other || a.power[i] != 0 || b.power[i] != 0;
    if (!percent || !other)
        return std::nullopt;
    for (int hint = 0; hint < k_percent; ++hint) {
        Type x = a;
        Type y = b;
        apply_hint(x, hint);
        apply_hint(y, hint);
        if (x.power == y.power)
            return x;
    }
    return std::nullopt;
}

// "Multiply two types".
std::optional<Type> multiply_types(Type a, Type b)
{
    if (!share_hints(a, b))
        return std::nullopt;
    for (std::size_t i = 0; i < a.power.size(); ++i)
        a.power[i] += b.power[i];
    return a;
}

Type invert_type(Type type)
{
    for (int& power : type.power)
        power = -power;
    return type;
}

// --- The values -------------------------------------------------------------------------

enum class Kind : std::uint8_t { Unit, Sum, Product, Negate, Invert, Min, Max, Clamp };

constexpr std::string_view interface_names[] = { "CSSUnitValue", "CSSMathSum", "CSSMathProduct", "CSSMathNegate", "CSSMathInvert", "CSSMathMin",
    "CSSMathMax", "CSSMathClamp" };
constexpr std::string_view operator_names[] = { "", "sum", "product", "negate", "invert", "min", "max", "clamp" };

// A CSSUnitValue (a number and its unit) or a CSSMathValue (its operands:
// one for negate and invert, three for clamp, one or more for the rest).
class NumericObject final : public js::Object {
public:
    NumericObject(js::Object* prototype, Kind the_kind)
        : Object(prototype, Class::Host)
        , kind(the_kind)
    {
    }
    Kind kind;
    double value = 0;
    std::string unit;
    std::vector<NumericObject*> operands;
    js::Object* array = nullptr; // the CSSNumericArray `values` answers, made when first read

    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        for (NumericObject* const operand : operands)
            tracer.visit(static_cast<js::Object*>(operand));
        tracer.visit(array);
    }
};

// A CSSNumericArray: the operands of the math value it belongs to.
class NumericArrayObject final : public js::Object {
public:
    NumericArrayObject(js::Object* prototype, NumericObject& the_owner)
        : Object(prototype, Class::Host)
        , owner(&the_owner)
    {
        mark_uncacheable();
    }
    NumericObject* owner;

    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(static_cast<js::Object*>(owner));
    }
    std::optional<js::Value> get(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& receiver) override
    {
        if (key.is_index())
            return key.as_index() < owner->operands.size() ? js::Value::object(owner->operands[key.as_index()]) : js::Value::undefined();
        return Object::get(interpreter, key, receiver);
    }
    std::optional<js::PropertyDescriptor> get_own_property(js::PropertyKey const& key) const override
    {
        if (key.is_index()) {
            if (key.as_index() < owner->operands.size())
                return js::PropertyDescriptor::data(js::Value::object(owner->operands[key.as_index()]), js::Enumerable);
            return std::nullopt;
        }
        return Object::get_own_property(key);
    }
};

NumericObject* this_numeric(js::Value const& value)
{
    return value.is_object() ? dynamic_cast<NumericObject*>(value.as_object()) : nullptr;
}

NumericObject* make_numeric(Realm::Internals& in, Kind kind)
{
    return in.interpreter.heap().allocate<NumericObject>(in.prototype(interface_names[static_cast<std::size_t>(kind)]), kind);
}

NumericObject* make_unit(Realm::Internals& in, double value, std::string_view unit)
{
    NumericObject* const object = make_numeric(in, Kind::Unit);
    object->value = value;
    object->unit = std::string(unit);
    return object;
}

NumericObject* make_math(Realm::Internals& in, Kind kind, std::vector<NumericObject*> operands)
{
    NumericObject* const object = make_numeric(in, kind);
    object->operands = std::move(operands);
    return object;
}

// The type of a value (§4.3.2, "the type of a CSSMathValue"); none when
// its parts do not go together.
std::optional<Type> type_of(NumericObject const& value)
{
    if (value.kind == Kind::Unit) {
        Unit const* const unit = unit_named(value.unit);
        return unit ? std::optional<Type>(type_of_unit(*unit)) : std::nullopt;
    }
    std::optional<Type> type;
    for (NumericObject const* const operand : value.operands) {
        std::optional<Type> const one = type_of(*operand);
        if (!one)
            return std::nullopt;
        if (!type)
            type = one;
        else
            type = value.kind == Kind::Product ? multiply_types(*type, *one) : add_types(*type, *one);
        if (!type)
            return std::nullopt;
    }
    if (type && value.kind == Kind::Invert)
        return invert_type(*type);
    return type;
}

// The types of several values added (multiplied, for a product).
bool types_go_together(std::vector<NumericObject*> const& values, bool product)
{
    std::optional<Type> type;
    for (NumericObject const* const value : values) {
        std::optional<Type> const one = type_of(*value);
        if (!one)
            return false;
        type = !type ? one : product ? multiply_types(*type, *one) : add_types(*type, *one);
        if (!type)
            return false;
    }
    return true;
}

bool equal_values(NumericObject const& a, NumericObject const& b)
{
    if (a.kind != b.kind)
        return false;
    if (a.kind == Kind::Unit)
        return a.unit == b.unit && a.value == b.value;
    if (a.operands.size() != b.operands.size())
        return false;
    for (std::size_t i = 0; i < a.operands.size(); ++i) {
        if (!equal_values(*a.operands[i], *b.operands[i]))
            return false;
    }
    return true;
}

// §6.5: a CSSMathValue is written as the math function it stands for.
std::string serialize(NumericObject const& value, bool nested, bool parenless)
{
    auto const part = [](NumericObject const& operand) { return serialize(operand, true, false); };
    auto const open = [&]() { return parenless ? std::string() : nested ? std::string("(") : std::string("calc("); };
    auto const close = [&]() { return parenless ? std::string() : std::string(")"); };
    switch (value.kind) {
    case Kind::Unit:
        return css::serialize_css_number(value.value) + (value.unit == "percent" ? "%" : value.unit == "number" ? "" : value.unit);
    case Kind::Min:
    case Kind::Max:
    case Kind::Clamp: {
        std::string text = value.kind == Kind::Min ? "min(" : value.kind == Kind::Max ? "max(" : "clamp(";
        for (std::size_t i = 0; i < value.operands.size(); ++i)
            text += (i ? ", " : "") + serialize(*value.operands[i], true, true);
        return text + ")";
    }
    case Kind::Sum: {
        std::string text = open() + part(*value.operands[0]);
        for (std::size_t i = 1; i < value.operands.size(); ++i) {
            NumericObject const& operand = *value.operands[i];
            text += operand.kind == Kind::Negate ? " - " + part(*operand.operands[0]) : " + " + part(operand);
        }
        return text + close();
    }
    case Kind::Negate:
        return open() + "-" + part(*value.operands[0]) + close();
    case Kind::Product: {
        std::string text = open() + part(*value.operands[0]);
        for (std::size_t i = 1; i < value.operands.size(); ++i) {
            NumericObject const& operand = *value.operands[i];
            text += operand.kind == Kind::Invert ? " / " + part(*operand.operands[0]) : " * " + part(operand);
        }
        return text + close();
    }
    case Kind::Invert:
        return open() + "1 / " + part(*value.operands[0]) + close();
    }
    return {};
}

// --- Sum values (§4.3.4: what to() and toSum() work on) -------------------------------

using UnitMap = std::map<std::string, int>;
struct SumItem {
    double value = 0;
    UnitMap units;
};

std::optional<Type> type_of_units(UnitMap const& map)
{
    Type type;
    for (auto const& [name, power] : map) {
        Unit const* const unit = unit_named(name);
        if (!unit)
            return std::nullopt;
        Type one = type_of_unit(*unit);
        for (int& p : one.power)
            p *= power;
        std::optional<Type> const next = multiply_types(type, one);
        if (!next)
            return std::nullopt;
        type = *next;
    }
    return type;
}

// "Create a sum value": the value as a sum of numbers of canonical units.
std::optional<std::vector<SumItem>> sum_value(NumericObject const& value)
{
    auto const one = [](NumericObject const& operand) -> std::optional<SumItem> {
        std::optional<std::vector<SumItem>> const sum = sum_value(operand);
        if (!sum || sum->size() != 1)
            return std::nullopt;
        return sum->front();
    };
    switch (value.kind) {
    case Kind::Unit: {
        Unit const* const unit = unit_named(value.unit);
        if (!unit)
            return std::nullopt;
        SumItem item { value.value * unit->factor, {} };
        if (unit->base != k_number)
            item.units[std::string(unit->canonical)] = 1;
        return std::vector<SumItem> { item };
    }
    case Kind::Sum: {
        std::vector<SumItem> values;
        for (NumericObject const* const operand : value.operands) {
            std::optional<std::vector<SumItem>> const sum = sum_value(*operand);
            if (!sum)
                return std::nullopt;
            for (SumItem const& item : *sum) {
                auto const same = std::find_if(values.begin(), values.end(), [&](SumItem const& have) { return have.units == item.units; });
                if (same != values.end())
                    same->value += item.value;
                else
                    values.push_back(item);
            }
        }
        std::optional<Type> type;
        for (SumItem const& item : values) {
            std::optional<Type> const of_item = type_of_units(item.units);
            if (!of_item)
                return std::nullopt;
            type = type ? add_types(*type, *of_item) : of_item;
            if (!type)
                return std::nullopt;
        }
        return values;
    }
    case Kind::Negate: {
        std::optional<std::vector<SumItem>> values = sum_value(*value.operands[0]);
        if (!values)
            return std::nullopt;
        for (SumItem& item : *values)
            item.value = -item.value;
        return values;
    }
    case Kind::Product: {
        std::vector<SumItem> values { SumItem { 1, {} } };
        for (NumericObject const* const operand : value.operands) {
            std::optional<std::vector<SumItem>> const sum = sum_value(*operand);
            if (!sum)
                return std::nullopt;
            std::vector<SumItem> next;
            for (SumItem const& a : values) {
                for (SumItem const& b : *sum) {
                    SumItem item { a.value * b.value, a.units };
                    for (auto const& [name, power] : b.units) {
                        if ((item.units[name] += power) == 0)
                            item.units.erase(name);
                    }
                    next.push_back(std::move(item));
                }
            }
            values = std::move(next);
        }
        return values;
    }
    case Kind::Invert: {
        std::optional<SumItem> item = one(*value.operands[0]);
        if (!item)
            return std::nullopt;
        item->value = 1 / item->value;
        for (auto& [name, power] : item->units)
            power = -power;
        return std::vector<SumItem> { *item };
    }
    case Kind::Min:
    case Kind::Max:
    case Kind::Clamp: {
        std::vector<SumItem> items;
        for (NumericObject const* const operand : value.operands) {
            std::optional<SumItem> const item = one(*operand);
            if (!item || (!items.empty() && items.front().units != item->units))
                return std::nullopt;
            items.push_back(*item);
        }
        if (items.empty())
            return std::nullopt;
        SumItem result = items.front();
        if (value.kind == Kind::Clamp && items.size() == 3) {
            result.value = std::max(items[0].value, std::min(items[1].value, items[2].value));
        } else {
            for (SumItem const& item : items)
                result.value = value.kind == Kind::Min ? std::min(result.value, item.value) : std::max(result.value, item.value);
        }
        return std::vector<SumItem> { result };
    }
    }
    return std::nullopt;
}

// "Create a CSSUnitValue from a sum value item": its number and unit.
std::optional<std::pair<double, std::string>> unit_of_item(SumItem const& item)
{
    if (item.units.empty())
        return std::pair { item.value, std::string("number") };
    if (item.units.size() != 1 || item.units.begin()->second != 1)
        return std::nullopt;
    return std::pair { item.value, item.units.begin()->first };
}

// A number of one unit as a number of another of its compatible set.
std::optional<double> converted(double value, std::string_view from, Unit const& to)
{
    Unit const* const unit = unit_named(from);
    if (!unit || unit->canonical != to.canonical)
        return std::nullopt;
    return value * unit->factor / to.factor;
}

// --- Arguments --------------------------------------------------------------------------

// A CSSNumberish: a number is a CSSUnitValue of the unit "number". Null
// having thrown.
NumericObject* rectify(Realm::Internals& in, js::Value const& value)
{
    if (NumericObject* const numeric = this_numeric(value))
        return numeric;
    std::optional<double> const number = in.interpreter.to_number(value);
    if (!number)
        return nullptr;
    if (!std::isfinite(*number)) {
        in.interpreter.throw_type_error("The provided double value is non-finite.");
        return nullptr;
    }
    return make_unit(in, *number, "number");
}

std::optional<std::vector<NumericObject*>> rectify_all(Realm::Internals& in, Args args)
{
    std::vector<NumericObject*> values;
    for (js::Value const& value : args) {
        NumericObject* const one = rectify(in, value);
        if (!one)
            return std::nullopt;
        values.push_back(one);
    }
    return values;
}

bool all_units(std::vector<NumericObject*> const& values)
{
    return std::all_of(values.begin(), values.end(), [](NumericObject const* v) { return v->kind == Kind::Unit; });
}

bool one_unit(std::vector<NumericObject*> const& values)
{
    return all_units(values) && std::all_of(values.begin(), values.end(), [&](NumericObject const* v) { return v->unit == values.front()->unit; });
}

// add(), and sub() once its arguments are negated; min() and max().
Native combine(js::Interpreter& interp, NumericObject& self, std::vector<NumericObject*> values, Kind kind)
{
    Realm::Internals& in = internals_of(interp);
    if (self.kind == kind)
        values.insert(values.begin(), self.operands.begin(), self.operands.end());
    else
        values.insert(values.begin(), &self);
    if (one_unit(values)) {
        double result = values.front()->value;
        for (std::size_t i = 1; i < values.size(); ++i) {
            double const v = values[i]->value;
            result = kind == Kind::Sum ? result + v : kind == Kind::Min ? std::min(result, v) : std::max(result, v);
        }
        return js::Value::object(make_unit(in, result, values.front()->unit));
    }
    if (!types_go_together(values, false))
        return interp.throw_type_error("Incompatible types");
    return js::Value::object(make_math(in, kind, std::move(values)));
}

// mul(), and div() once its arguments are inverted.
Native multiply(js::Interpreter& interp, NumericObject& self, std::vector<NumericObject*> values)
{
    Realm::Internals& in = internals_of(interp);
    if (self.kind == Kind::Product)
        values.insert(values.begin(), self.operands.begin(), self.operands.end());
    else
        values.insert(values.begin(), &self);
    if (all_units(values)) {
        std::string unit = "number";
        std::size_t dimensions = 0;
        double product = 1;
        for (NumericObject const* const value : values) {
            product *= value->value;
            if (value->unit != "number") {
                unit = value->unit;
                ++dimensions;
            }
        }
        if (dimensions <= 1)
            return js::Value::object(make_unit(in, product, unit));
    }
    if (!types_go_together(values, true))
        return interp.throw_type_error("Incompatible types");
    return js::Value::object(make_math(in, Kind::Product, std::move(values)));
}

template<Kind kind>
Native combine_operation(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    NumericObject* const self = this_numeric(this_value);
    if (!self)
        return interp.throw_type_error("Illegal invocation");
    js::Heap::NoCollect const guard(interp.heap());
    std::optional<std::vector<NumericObject*>> values = rectify_all(internals_of(interp), args);
    if (!values)
        return std::nullopt;
    return combine(interp, *self, std::move(*values), kind);
}

// --- CSSNumericValue.parse --------------------------------------------------------------

// A value as it is read, before it is made into objects.
struct Tree {
    Kind kind = Kind::Unit;
    double value = 0;
    std::string unit;
    std::vector<Tree> operands;
};

Tree unit_tree(double value, std::string unit)
{
    Tree tree;
    tree.value = value;
    tree.unit = std::move(unit);
    return tree;
}

Tree math_tree(Kind kind, std::vector<Tree> operands)
{
    Tree tree;
    tree.kind = kind;
    tree.operands = std::move(operands);
    return tree;
}

// A math expression (css-values-4 §10.1) read into a tree, simplified the
// way the function is when it is parsed: numbers of compatible units in a
// sum are added, numbers multiply into the one dimension of a product.
class MathReader {
public:
    explicit MathReader(std::vector<css::ComponentValue> const& values)
        : m_values(values)
    {
    }

    // The whole of the values as one sum.
    std::optional<Tree> whole()
    {
        std::optional<Tree> tree = sum();
        skip_space();
        if (m_at != m_values.size())
            return std::nullopt;
        return tree;
    }

    // One value and nothing else: a number, or a math function.
    std::optional<Tree> single()
    {
        skip_space();
        if (m_at >= m_values.size())
            return std::nullopt;
        bool const calc = m_values[m_at].is_function() && ascii_ci_equals(m_values[m_at].function().name, "calc");
        std::optional<Tree> tree = value();
        skip_space();
        if (!tree || m_at != m_values.size())
            return std::nullopt;
        // calc() around one number is a sum of it.
        if (calc && tree->kind == Kind::Unit)
            return math_tree(Kind::Sum, { *tree });
        return tree;
    }

private:
    using TokenType = css::Token::Type;

    void skip_space()
    {
        while (m_at < m_values.size() && m_values[m_at].is_token(TokenType::Whitespace))
            ++m_at;
    }
    bool at_delim(char32_t delim) const
    {
        return m_at < m_values.size() && m_values[m_at].is_token(TokenType::Delim) && m_values[m_at].token().delim == delim;
    }

    static bool compatible(Tree const& a, Tree const& b)
    {
        Unit const* const ua = unit_named(a.unit);
        Unit const* const ub = unit_named(b.unit);
        return a.kind == Kind::Unit && b.kind == Kind::Unit && ua && ub && ua->canonical == ub->canonical;
    }

    std::optional<Tree> sum()
    {
        std::vector<Tree> terms;
        bool negative = false;
        while (true) {
            std::optional<Tree> term = product();
            if (!term)
                return std::nullopt;
            auto const same = std::find_if(terms.begin(), terms.end(), [&](Tree const& have) { return compatible(have, *term); });
            if (same != terms.end()) {
                // Two numbers of one compatible set: one number, in the
                // canonical unit when their units differ.
                Unit const& to = *unit_named(same->unit == term->unit ? std::string_view(same->unit) : unit_named(same->unit)->canonical);
                double const add = *converted(term->value, term->unit, to);
                same->value = *converted(same->value, same->unit, to) + (negative ? -add : add);
                same->unit = std::string(to.name);
            } else if (negative) {
                terms.push_back(math_tree(Kind::Negate, { std::move(*term) }));
            } else {
                terms.push_back(std::move(*term));
            }
            // A + or - has white space on both sides.
            std::size_t const before = m_at;
            bool const space = m_at < m_values.size() && m_values[m_at].is_token(TokenType::Whitespace);
            skip_space();
            if (space && (at_delim(U'+') || at_delim(U'-')) && m_at + 1 < m_values.size() && m_values[m_at + 1].is_token(TokenType::Whitespace)) {
                negative = at_delim(U'-');
                m_at += 2;
                continue;
            }
            m_at = before;
            break;
        }
        if (terms.size() == 1)
            return std::move(terms.front());
        return math_tree(Kind::Sum, std::move(terms));
    }

    std::optional<Tree> product()
    {
        std::vector<Tree> factors;
        bool divide = false;
        while (true) {
            skip_space();
            std::optional<Tree> factor = value();
            if (!factor)
                return std::nullopt;
            bool const number = factor->kind == Kind::Unit && factor->unit == "number";
            // A number multiplies into a number or the dimension there
            // is; a dimension into a number.
            auto const into = std::find_if(factors.begin(), factors.end(),
                [&](Tree const& have) { return have.kind == Kind::Unit && (number || (have.unit == "number" && !divide)); });
            if (factor->kind == Kind::Unit && into != factors.end() && (number || !divide)) {
                into->value = divide ? into->value / factor->value : into->value * factor->value;
                if (!number)
                    into->unit = factor->unit;
            } else if (divide) {
                factors.push_back(math_tree(Kind::Invert, { std::move(*factor) }));
            } else {
                factors.push_back(std::move(*factor));
            }
            std::size_t const before = m_at;
            skip_space();
            if (at_delim(U'*') || at_delim(U'/')) {
                divide = at_delim(U'/');
                ++m_at;
                continue;
            }
            m_at = before;
            break;
        }
        if (factors.size() == 1)
            return std::move(factors.front());
        return math_tree(Kind::Product, std::move(factors));
    }

    std::optional<Tree> value()
    {
        if (m_at >= m_values.size())
            return std::nullopt;
        css::ComponentValue const& v = m_values[m_at++];
        if (v.is_token(TokenType::Number))
            return unit_tree(v.token().numeric_value, "number");
        if (v.is_token(TokenType::Percentage))
            return unit_tree(v.token().numeric_value, "percent");
        if (v.is_token(TokenType::Dimension)) {
            std::optional<std::string> const unit = known_unit(v.token().unit);
            if (!unit || *unit == "number" || *unit == "percent")
                return std::nullopt;
            return unit_tree(v.token().numeric_value, *unit);
        }
        if (v.is_block() && v.block().open == TokenType::OpenParen)
            return MathReader(v.block().values).whole();
        if (!v.is_function())
            return std::nullopt;
        css::FunctionValue const& function = v.function();
        if (ascii_ci_equals(function.name, "calc"))
            return MathReader(function.values).whole();
        Kind const kind = ascii_ci_equals(function.name, "min") ? Kind::Min
            : ascii_ci_equals(function.name, "max") ? Kind::Max
            : ascii_ci_equals(function.name, "clamp") ? Kind::Clamp
            : Kind::Unit;
        if (kind == Kind::Unit)
            return std::nullopt;
        // The arguments, each a sum, between commas.
        std::vector<Tree> arguments;
        std::vector<css::ComponentValue> one;
        for (std::size_t i = 0; i <= function.values.size(); ++i) {
            if (i < function.values.size() && !function.values[i].is_token(TokenType::Comma)) {
                one.push_back(function.values[i]);
                continue;
            }
            std::optional<Tree> argument = MathReader(one).whole();
            if (!argument)
                return std::nullopt;
            arguments.push_back(std::move(*argument));
            one.clear();
        }
        if (kind == Kind::Clamp && arguments.size() != 3)
            return std::nullopt;
        return math_tree(kind, std::move(arguments));
    }

    std::vector<css::ComponentValue> const& m_values;
    std::size_t m_at = 0;
};

NumericObject* reify(Realm::Internals& in, Tree const& tree)
{
    if (tree.kind == Kind::Unit)
        return make_unit(in, tree.value, tree.unit);
    std::vector<NumericObject*> operands;
    for (Tree const& operand : tree.operands)
        operands.push_back(reify(in, operand));
    return make_math(in, tree.kind, std::move(operands));
}

// --- The constructors -------------------------------------------------------------------

// CSSMathSum, CSSMathProduct, CSSMathMin and CSSMathMax: one or more values
// whose types go together.
template<Kind kind>
Native construct_variadic(js::Interpreter& interp, Args args, js::Object*)
{
    Realm::Internals& in = internals_of(interp);
    js::Heap::NoCollect const guard(interp.heap());
    std::optional<std::vector<NumericObject*>> values = rectify_all(in, args);
    if (!values)
        return std::nullopt;
    if (values->empty())
        return in.throw_dom_exception("SyntaxError", "Arguments can't be empty");
    if (!types_go_together(*values, kind == Kind::Product))
        return interp.throw_type_error("Incompatible types");
    return js::Value::object(make_math(in, kind, std::move(*values)));
}

// CSSMathNegate and CSSMathInvert: one value.
template<Kind kind>
Native construct_unary(js::Interpreter& interp, Args args, js::Object*)
{
    Realm::Internals& in = internals_of(interp);
    js::Heap::NoCollect const guard(interp.heap());
    NumericObject* const value = rectify(in, js::argument(args, 0));
    if (!value)
        return std::nullopt;
    return js::Value::object(make_math(in, kind, { value }));
}

Native construct_clamp(js::Interpreter& interp, Args args, js::Object*)
{
    Realm::Internals& in = internals_of(interp);
    if (args.size() < 3)
        return interp.throw_type_error("Failed to construct 'CSSMathClamp': 3 arguments required, but only " + std::to_string(args.size()) + " present.");
    js::Heap::NoCollect const guard(interp.heap());
    std::optional<std::vector<NumericObject*>> values = rectify_all(in, args.first(3));
    if (!values)
        return std::nullopt;
    if (!types_go_together(*values, false))
        return interp.throw_type_error("Incompatible types");
    return js::Value::object(make_math(in, Kind::Clamp, std::move(*values)));
}

template<Kind kind>
void define_variadic(Realm::Internals& in, js::Object* math_value)
{
    define_interface(in, interface_names[static_cast<std::size_t>(kind)], math_value, &construct_variadic<kind>, 0);
}

}

js::Value make_unit_value(Realm::Internals& in, double value, std::string unit)
{
    return js::Value::object(make_unit(in, value, unit));
}

std::optional<std::pair<double, std::string>> unit_value_of(js::Value const& value)
{
    if (NumericObject const* const object = this_numeric(value); object && object->kind == Kind::Unit)
        return std::pair { object->value, object->unit };
    return std::nullopt;
}

namespace {

// --- Colors (§4.6) ------------------------------------------------------------------------

// A CSSKeywordValue: a word.
class KeywordObject final : public js::Object {
public:
    KeywordObject(js::Object* prototype, std::string the_word)
        : Object(prototype, Class::Host)
        , word(std::move(the_word))
    {
    }
    std::string word;
};

// What a channel of a color takes: a plain number is short for a
// percentage (a hundredth of one), for an angle in degrees, or for itself.
enum class ChannelKind : std::uint8_t { NumberOrPercent, Percent, Number, Angle, AngleValue };

struct ColorInterface {
    std::string_view name;
    std::string_view function;
    struct Channel {
        std::string_view name;
        ChannelKind kind;
    };
    std::array<Channel, 4> channels;
};

constexpr ColorInterface::Channel alpha_channel { "alpha", ChannelKind::Percent };
constexpr ColorInterface color_interfaces[] = {
    { "CSSRGB", "rgb", { { { "r", ChannelKind::NumberOrPercent }, { "g", ChannelKind::NumberOrPercent }, { "b", ChannelKind::NumberOrPercent }, alpha_channel } } },
    { "CSSHSL", "hsl", { { { "h", ChannelKind::Angle }, { "s", ChannelKind::Percent }, { "l", ChannelKind::Percent }, alpha_channel } } },
    { "CSSHWB", "hwb", { { { "h", ChannelKind::AngleValue }, { "w", ChannelKind::Percent }, { "b", ChannelKind::Percent }, alpha_channel } } },
    { "CSSLab", "lab", { { { "l", ChannelKind::Percent }, { "a", ChannelKind::Number }, { "b", ChannelKind::Number }, alpha_channel } } },
    { "CSSLCH", "lch", { { { "l", ChannelKind::Percent }, { "c", ChannelKind::Percent }, { "h", ChannelKind::Angle }, alpha_channel } } },
    { "CSSOKLab", "oklab", { { { "l", ChannelKind::Percent }, { "a", ChannelKind::Number }, { "b", ChannelKind::Number }, alpha_channel } } },
    { "CSSOKLCH", "oklch", { { { "l", ChannelKind::Percent }, { "c", ChannelKind::Percent }, { "h", ChannelKind::Angle }, alpha_channel } } },
};

// A color as its function writes it: three channels and an alpha, each a
// CSSNumericValue or a word (`none`).
class ColorObject final : public js::Object {
public:
    ColorObject(js::Object* prototype, ColorInterface const& the_kind)
        : Object(prototype, Class::Host)
        , kind(&the_kind)
    {
    }
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        for (js::Object* const channel : channels)
            tracer.visit(channel);
    }
    ColorInterface const* kind;
    std::array<js::Object*, 4> channels {};
};

template<typename T>
T* host_object(js::Value const& value)
{
    return value.is_object() ? dynamic_cast<T*>(value.as_object()) : nullptr;
}

// A channel's value from what a script gives for it. Null having thrown.
js::Object* color_channel(Realm::Internals& in, js::Value const& value, ChannelKind kind)
{
    auto const wrong = [&]() -> js::Object* {
        in.throw_dom_exception("SyntaxError", "The value is not one this color channel takes.");
        return nullptr;
    };
    NumericObject* numeric = this_numeric(value);
    if (!numeric) {
        if (kind == ChannelKind::AngleValue) {
            in.interpreter.throw_type_error("The provided value is not of type 'CSSNumericValue'.");
            return nullptr;
        }
        if (auto* const word = host_object<KeywordObject>(value))
            return word;
        if (!value.is_number()) {
            // Text is a word; only the hue of an hsl() keeps one that means nothing.
            std::optional<std::string> const text = in.to_utf8(value);
            if (!text)
                return nullptr;
            if (*text != "none" && kind != ChannelKind::Angle)
                return wrong();
            return in.interpreter.heap().allocate<KeywordObject>(in.prototype("CSSKeywordValue"), *text);
        }
        double const number = value.as_number();
        if (!std::isfinite(number)) {
            in.interpreter.throw_type_error("The provided double value is non-finite.");
            return nullptr;
        }
        if (kind == ChannelKind::Number)
            return make_unit(in, number, "number");
        return kind == ChannelKind::Angle ? make_unit(in, number, "deg") : make_unit(in, number * 100, "percent");
    }
    std::optional<Type> const type = type_of(*numeric);
    if (!type)
        return wrong();
    Type percent;
    percent.power[k_percent] = 1;
    Type angle;
    angle.power[k_angle] = 1;
    bool const is_number = type->power == Type {}.power;
    bool const is_percent = type->power == percent.power;
    bool const fits = kind == ChannelKind::Percent ? is_percent
        : kind == ChannelKind::Angle || kind == ChannelKind::AngleValue ? type->power == angle.power
                                                                        : is_number || is_percent;
    return fits ? numeric : wrong();
}

std::string color_text(ColorObject const& color)
{
    auto const channel = [&](std::size_t i) {
        if (auto const* const numeric = dynamic_cast<NumericObject const*>(color.channels[i]))
            return serialize(*numeric, false, false);
        auto const* const word = dynamic_cast<KeywordObject const*>(color.channels[i]);
        return word ? word->word : std::string("none");
    };
    std::string text = std::string(color.kind->function) + "(" + channel(0) + " " + channel(1) + " " + channel(2);
    auto const* const alpha = dynamic_cast<NumericObject const*>(color.channels[3]);
    if (!alpha || alpha->kind != Kind::Unit || alpha->value != 100)
        text += " / " + channel(3);
    return text + ")";
}

Native make_color(Realm::Internals& in, ColorInterface const& kind, Args args)
{
    js::Heap::NoCollect const guard(in.interpreter.heap());
    auto* const color = in.interpreter.heap().allocate<ColorObject>(in.prototype(kind.name), kind);
    for (std::size_t i = 0; i < 4; ++i) {
        js::Value const given = js::argument(args, i);
        color->channels[i] = i == 3 && given.is_undefined() ? make_unit(in, 100, "percent") : color_channel(in, given, kind.channels[i].kind);
        if (!color->channels[i])
            return std::nullopt;
    }
    return js::Value::object(color);
}

// CSSColorValue.parse: a color in the function it is written in, a name or
// a hex color as rgb(), a system color as the word it is.
Native parse_color(Realm::Internals& in, js::Value const& value)
{
    std::optional<std::string> const given = in.to_utf8(value);
    if (!given)
        return std::nullopt;
    std::string text = ascii_lower(*given);
    std::optional<Color> const color = css::parse_color_text(text);
    if (!color)
        return in.throw_dom_exception("SyntaxError", "'" + *given + "' is not a color.");
    js::Heap::NoCollect const guard(in.interpreter.heap());
    std::size_t const open = text.find('(');
    std::string const function = open == std::string::npos ? std::string() : text.substr(0, open);
    if (css::is_system_color_name(text))
        return js::Value::object(in.interpreter.heap().allocate<KeywordObject>(in.prototype("CSSKeywordValue"), text));
    for (ColorInterface const& kind : color_interfaces) {
        if (kind.function == "rgb" || (kind.function != function && !(kind.function == "hsl" && function == "hsla")))
            continue;
        auto* const made = in.interpreter.heap().allocate<ColorObject>(in.prototype(kind.name), kind);
        std::size_t at = 0;
        for (css::ComponentValue const& outer : css::parse_component_value_list(text)) {
            if (!outer.is_function())
                continue;
            for (css::ComponentValue const& item : outer.function().values) {
                bool const number = item.is_token(css::Token::Type::Number);
                bool const percent = item.is_token(css::Token::Type::Percentage);
                bool const dimension = item.is_token(css::Token::Type::Dimension);
                if (at >= 4 || (!number && !percent && !dimension && !item.is_token(css::Token::Type::Ident)))
                    continue;
                ChannelKind const channel = kind.channels[at].kind;
                double const amount = item.is_token(css::Token::Type::Ident) ? 0 : static_cast<double>(item.token().numeric_value);
                if (item.is_token(css::Token::Type::Ident))
                    made->channels[at] = in.interpreter.heap().allocate<KeywordObject>(in.prototype("CSSKeywordValue"), item.token().value);
                else if (dimension)
                    made->channels[at] = make_unit(in, amount, ascii_lower(item.token().unit));
                else if (percent)
                    made->channels[at] = make_unit(in, amount, "percent");
                else if (channel == ChannelKind::Angle || channel == ChannelKind::AngleValue)
                    made->channels[at] = make_unit(in, amount, "deg");
                else if (channel == ChannelKind::Percent)
                    made->channels[at] = make_unit(in, at == 3 ? amount * 100 : amount, "percent");
                else
                    made->channels[at] = make_unit(in, amount, "number");
                ++at;
            }
        }
        if (at == 3)
            made->channels[3] = make_unit(in, 100, "percent");
        if (at >= 3)
            return js::Value::object(made);
    }
    auto* const made = in.interpreter.heap().allocate<ColorObject>(in.prototype("CSSRGB"), color_interfaces[0]);
    made->channels = { make_unit(in, color->r, "number"), make_unit(in, color->g, "number"), make_unit(in, color->b, "number"),
        make_unit(in, std::round(color->a / 255.0 * 1000) / 10, "percent") };
    return js::Value::object(made);
}

void install_color_values(Realm::Internals& in, js::Object& style_value)
{
    js::Object* const keyword = define_interface(in, "CSSKeywordValue", &style_value, [](js::Interpreter& interp, Args args, js::Object*) -> Native {
        Realm::Internals& internals = internals_of(interp);
        if (args.empty())
            return interp.throw_type_error("Failed to construct 'CSSKeywordValue': 1 argument required, but only 0 present.");
        std::optional<std::string> const word = internals.to_utf8(args[0]);
        if (!word)
            return std::nullopt;
        if (word->empty())
            return interp.throw_type_error("Failed to construct 'CSSKeywordValue': a keyword is not empty.");
        return js::Value::object(interp.heap().allocate<KeywordObject>(internals.prototype("CSSKeywordValue"), *word));
    }, 1);
    define_getter(in, *keyword, "value",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            auto const* const self = host_object<KeywordObject>(this_value);
            return self ? Native(internals_of(interp).string(self->word)) : interp.throw_type_error("Illegal invocation");
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            auto* const self = host_object<KeywordObject>(this_value);
            if (!self)
                return interp.throw_type_error("Illegal invocation");
            std::optional<std::string> const word = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!word)
                return std::nullopt;
            if (word->empty())
                return interp.throw_type_error("Failed to set the 'value' property on 'CSSKeywordValue': a keyword is not empty.");
            self->word = *word;
            return js::Value::undefined();
        });

    js::Object* const base = define_interface(in, "CSSColorValue", &style_value);
    std::optional<js::Value> const constructor = base->get(in.interpreter, in.interpreter.key("constructor"), js::Value::object(base));
    if (constructor && constructor->is_object()) {
        define_operation(in.interpreter, *constructor->as_object(), "parse", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            if (args.empty())
                return interp.throw_type_error("Failed to execute 'parse' on 'CSSColorValue': 1 argument required, but only 0 present.");
            return parse_color(internals_of(interp), args[0]);
        });
    }
    for (ColorInterface const& kind : color_interfaces) {
        js::Object* const prototype = define_interface(in, kind.name, base, js::NativeFunction::ConstructCallback([&kind](js::Interpreter& interp, Args args, js::Object*) -> Native {
            if (args.size() < 3)
                return interp.throw_type_error("Failed to construct '" + std::string(kind.name) + "': 3 arguments required, but only " + std::to_string(args.size()) + " present.");
            return make_color(internals_of(interp), kind, args);
        }), 3);
        for (std::size_t i = 0; i < 4; ++i) {
            define_getter(in, *prototype, kind.channels[i].name,
                js::NativeFunction::Callback([&kind, i](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                    auto const* const self = host_object<ColorObject>(this_value);
                    if (!self || self->kind != &kind)
                        return interp.throw_type_error("Illegal invocation");
                    return js::Value::object(self->channels[i]);
                }),
                js::NativeFunction::Callback([&kind, i](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                    auto* const self = host_object<ColorObject>(this_value);
                    if (!self || self->kind != &kind)
                        return interp.throw_type_error("Illegal invocation");
                    js::Object* const channel = color_channel(internals_of(interp), js::argument(args, 0), kind.channels[i].kind);
                    if (!channel)
                        return std::nullopt;
                    self->channels[i] = channel;
                    return js::Value::undefined();
                }));
        }
    }
}

} // namespace

std::optional<std::string> color_value_text(js::Value const& value)
{
    if (auto const* const color = host_object<ColorObject>(value))
        return color_text(*color);
    return std::nullopt;
}

std::optional<std::string> numeric_value_text(js::Value const& value)
{
    if (NumericObject const* const object = this_numeric(value))
        return serialize(*object, false, false);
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
            NumericObject* const object = this_numeric(this_value);
            if (!object || object->kind != Kind::Unit)
                return interp.throw_type_error("Illegal invocation");
            return js::Value::number(object->value);
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            NumericObject* const object = this_numeric(this_value);
            if (!object || object->kind != Kind::Unit)
                return interp.throw_type_error("Illegal invocation");
            std::optional<double> const number = interp.to_number(js::argument(args, 0));
            if (!number)
                return std::nullopt;
            object->value = *number;
            return js::Value::undefined();
        });
    define_getter(in, *unit_value, "unit", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        NumericObject* const object = this_numeric(this_value);
        if (!object || object->kind != Kind::Unit)
            return interp.throw_type_error("Illegal invocation");
        return internals_of(interp).string(object->unit);
    });
    define_operation(interpreter, *style_value, "toString", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        if (std::optional<std::string> const color = color_value_text(this_value))
            return internals_of(interp).string(*color);
        if (auto const* const word = host_object<KeywordObject>(this_value))
            return internals_of(interp).string(word->word);
        NumericObject* const object = this_numeric(this_value);
        if (!object)
            return interp.throw_type_error("Illegal invocation");
        return internals_of(interp).string(serialize(*object, false, false));
    });
    install_color_values(in, *style_value);

    // The arithmetic of every numeric value (§4.3.1).
    define_operation(interpreter, *numeric, "add", 0, &combine_operation<Kind::Sum>);
    define_operation(interpreter, *numeric, "min", 0, &combine_operation<Kind::Min>);
    define_operation(interpreter, *numeric, "max", 0, &combine_operation<Kind::Max>);
    define_operation(interpreter, *numeric, "sub", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        NumericObject* const self = this_numeric(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        Realm::Internals& internals = internals_of(interp);
        js::Heap::NoCollect const guard(interp.heap());
        std::optional<std::vector<NumericObject*>> values = rectify_all(internals, args);
        if (!values)
            return std::nullopt;
        // Each argument negated: a negation's own value, a number with
        // its sign turned, a negation of anything else.
        for (NumericObject*& value : *values) {
            if (value->kind == Kind::Negate)
                value = value->operands[0];
            else if (value->kind == Kind::Unit)
                value = make_unit(internals, -value->value, value->unit);
            else
                value = make_math(internals, Kind::Negate, { value });
        }
        return combine(interp, *self, std::move(*values), Kind::Sum);
    });
    define_operation(interpreter, *numeric, "mul", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        NumericObject* const self = this_numeric(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        js::Heap::NoCollect const guard(interp.heap());
        std::optional<std::vector<NumericObject*>> values = rectify_all(internals_of(interp), args);
        if (!values)
            return std::nullopt;
        return multiply(interp, *self, std::move(*values));
    });
    define_operation(interpreter, *numeric, "div", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        NumericObject* const self = this_numeric(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        Realm::Internals& internals = internals_of(interp);
        js::Heap::NoCollect const guard(interp.heap());
        std::optional<std::vector<NumericObject*>> values = rectify_all(internals, args);
        if (!values)
            return std::nullopt;
        // Each argument inverted: an inversion's own value, one over a
        // plain number (never over zero), an inversion of anything else.
        for (NumericObject*& value : *values) {
            if (value->kind == Kind::Invert) {
                value = value->operands[0];
            } else if (value->kind == Kind::Unit && value->unit == "number") {
                if (value->value == 0)
                    return interp.throw_range_error("Can't divide by zero");
                value = make_unit(internals, 1 / value->value, "number");
            } else {
                value = make_math(internals, Kind::Invert, { value });
            }
        }
        return multiply(interp, *self, std::move(*values));
    });
    define_operation(interpreter, *numeric, "equals", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        NumericObject* const self = this_numeric(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        js::Heap::NoCollect const guard(interp.heap());
        std::optional<std::vector<NumericObject*>> const values = rectify_all(internals_of(interp), args);
        if (!values)
            return std::nullopt;
        return js::Value::boolean(std::all_of(values->begin(), values->end(), [&](NumericObject const* value) { return equal_values(*self, *value); }));
    });
    define_operation(interpreter, *numeric, "to", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        NumericObject* const self = this_numeric(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
        if (!text)
            return std::nullopt;
        std::optional<std::string> const name = known_unit(*text);
        if (!name)
            return internals.throw_dom_exception("SyntaxError", "Invalid unit for conversion");
        Unit const& unit = *unit_named(*name);
        std::optional<std::vector<SumItem>> const sum = sum_value(*self);
        if (!sum || sum->size() != 1)
            return interp.throw_type_error("Cannot convert to " + *name);
        std::optional<std::pair<double, std::string>> const item = unit_of_item(sum->front());
        std::optional<double> const value = item ? converted(item->first, item->second, unit) : std::nullopt;
        if (!value)
            return interp.throw_type_error("Cannot convert to " + *name);
        return make_unit_value(internals, *value, *name);
    });
    define_operation(interpreter, *numeric, "toSum", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        NumericObject* const self = this_numeric(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        Realm::Internals& internals = internals_of(interp);
        std::vector<Unit const*> wanted;
        for (js::Value const& argument : args) {
            std::optional<std::string> const text = internals.to_utf8(argument);
            if (!text)
                return std::nullopt;
            std::optional<std::string> const name = known_unit(*text);
            if (!name)
                return internals.throw_dom_exception("SyntaxError", "Invalid unit for conversion");
            wanted.push_back(unit_named(*name));
        }
        std::optional<std::vector<SumItem>> const sum = sum_value(*self);
        if (!sum)
            return interp.throw_type_error("Cannot convert to a sum");
        std::vector<std::pair<double, std::string>> values;
        for (SumItem const& item : *sum) {
            std::optional<std::pair<double, std::string>> const one = unit_of_item(item);
            if (!one)
                return interp.throw_type_error("Cannot convert to a sum");
            values.push_back(*one);
        }
        js::Heap::NoCollect const guard(interp.heap());
        std::vector<NumericObject*> result;
        if (wanted.empty()) {
            std::sort(values.begin(), values.end(), [](auto const& a, auto const& b) { return a.second < b.second; });
            for (auto const& [value, unit] : values)
                result.push_back(make_unit(internals, value, unit));
        } else {
            // Each unit asked for takes what converts to it, in the
            // order asked; nothing may be left over.
            for (Unit const* const unit : wanted) {
                double total = 0;
                for (auto it = values.begin(); it != values.end();) {
                    if (std::optional<double> const value = converted(it->first, it->second, *unit)) {
                        total += *value;
                        it = values.erase(it);
                    } else {
                        ++it;
                    }
                }
                result.push_back(make_unit(internals, total, unit->name));
            }
            if (!values.empty())
                return interp.throw_type_error("Cannot convert to a sum: units are left over");
        }
        // The sum is a CSSMathSum like any other: its units add.
        if (!types_go_together(result, false))
            return interp.throw_type_error("Cannot convert to a sum: the units do not add");
        return js::Value::object(make_math(internals, Kind::Sum, std::move(result)));
    });
    define_operation(interpreter, *numeric, "type", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        NumericObject* const self = this_numeric(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        Realm::Internals& internals = internals_of(interp);
        Type const type = type_of(*self).value_or(Type {});
        js::Heap::NoCollect const guard(interp.heap());
        js::Object* const result = interp.new_object();
        for (std::size_t i = 0; i < type.power.size(); ++i) {
            if (type.power[i] != 0)
                result->put(interp.key(base_names[i]), js::Value::number(type.power[i]), js::default_attributes);
        }
        if (type.hint >= 0)
            result->put(interp.key("percentHint"), internals.string(std::string(base_names[static_cast<std::size_t>(type.hint)])), js::default_attributes);
        return js::Value::object(result);
    });

    // CSSMathValue and its kinds (§4.3.5), and the array their operands
    // are read as.
    js::Object* math_value = define_interface(in, "CSSMathValue", numeric);
    define_getter(in, *math_value, "operator", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        NumericObject* const object = this_numeric(this_value);
        if (!object || object->kind == Kind::Unit)
            return interp.throw_type_error("Illegal invocation");
        return internals_of(interp).string(std::string(operator_names[static_cast<std::size_t>(object->kind)]));
    });
    js::Object* numeric_array = define_interface(in, "CSSNumericArray", nullptr);
    define_getter(in, *numeric_array, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const array = this_value.is_object() ? dynamic_cast<NumericArrayObject*>(this_value.as_object()) : nullptr;
        if (!array)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::number(static_cast<double>(array->owner->operands.size()));
    });
    {
        // A value iterator's members are the Array prototype's own
        // (WebIDL §3.7.10.1), generic over length and indices.
        js::Object* const array_prototype = interpreter.intrinsics().array_prototype;
        for (std::string_view const name : { "entries", "keys", "values" }) {
            if (std::optional<js::PropertyDescriptor> const own = array_prototype->get_own_property(interpreter.key(name)); own && own->value)
                numeric_array->put(interpreter.key(name), *own->value, js::Writable | js::Enumerable | js::Configurable);
        }
        // (forEach is written in script, which runs at the first use of
        // one of its methods: the same function then, not made now.)
        numeric_array->put_lazy_value(interpreter.key("forEach"), js::array_method_in_script, *interpreter.current_realm(),
            js::Writable | js::Enumerable | js::Configurable);
        if (std::optional<js::PropertyDescriptor> const values = array_prototype->get_own_property(interpreter.key("values")); values && values->value)
            numeric_array->put(js::PropertyKey::symbol(interpreter.atoms().symbol_iterator), *values->value, js::Writable | js::Configurable);
    }
    define_variadic<Kind::Sum>(in, math_value);
    define_variadic<Kind::Product>(in, math_value);
    define_variadic<Kind::Min>(in, math_value);
    define_variadic<Kind::Max>(in, math_value);
    define_interface(in, "CSSMathNegate", math_value, &construct_unary<Kind::Negate>, 1);
    define_interface(in, "CSSMathInvert", math_value, &construct_unary<Kind::Invert>, 1);
    define_interface(in, "CSSMathClamp", math_value, &construct_clamp, 3);
    for (std::string_view const name : { "CSSMathSum", "CSSMathProduct", "CSSMathMin", "CSSMathMax" }) {
        define_getter(in, *in.prototype(name), "values", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            NumericObject* const object = this_numeric(this_value);
            if (!object || object->kind == Kind::Unit)
                return interp.throw_type_error("Illegal invocation");
            if (!object->array)
                object->array = interp.heap().allocate<NumericArrayObject>(internals_of(interp).prototype("CSSNumericArray"), *object);
            return js::Value::object(object->array);
        });
    }
    for (std::string_view const name : { "CSSMathNegate", "CSSMathInvert" }) {
        define_getter(in, *in.prototype(name), "value", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            NumericObject* const object = this_numeric(this_value);
            if (!object || (object->kind != Kind::Negate && object->kind != Kind::Invert))
                return interp.throw_type_error("Illegal invocation");
            return js::Value::object(object->operands[0]);
        });
    }
    {
        js::Object& clamp = *in.prototype("CSSMathClamp");
        define_getter(in, clamp, "lower", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            NumericObject* const object = this_numeric(this_value);
            if (!object || object->kind != Kind::Clamp)
                return interp.throw_type_error("Illegal invocation");
            return js::Value::object(object->operands[0]);
        });
        define_getter(in, clamp, "value", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            NumericObject* const object = this_numeric(this_value);
            if (!object || object->kind != Kind::Clamp)
                return interp.throw_type_error("Illegal invocation");
            return js::Value::object(object->operands[1]);
        });
        define_getter(in, clamp, "upper", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            NumericObject* const object = this_numeric(this_value);
            if (!object || object->kind != Kind::Clamp)
                return interp.throw_type_error("Illegal invocation");
            return js::Value::object(object->operands[2]);
        });
    }

    // CSSNumericValue.parse(): a number, or a math function, from its text.
    if (std::optional<js::Value> const constructor = interpreter.get(js::Value::object(interpreter.global()), "CSSNumericValue");
        constructor && constructor->is_object()) {
        define_operation(interpreter, *constructor->as_object(), "parse", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            std::vector<css::ComponentValue> const values = css::parse_component_value_list(*text);
            std::optional<Tree> const tree = MathReader(values).single();
            if (!tree)
                return internals.throw_dom_exception("SyntaxError", "Failed to execute 'parse' on 'CSSNumericValue': Invalid math expression");
            js::Heap::NoCollect const guard(interp.heap());
            NumericObject* const value = reify(internals, *tree);
            if (!type_of(*value))
                return internals.throw_dom_exception("SyntaxError", "Failed to execute 'parse' on 'CSSNumericValue': Incompatible types");
            return js::Value::object(value);
        });
    }

    // CSS.px(), CSS.percent() and the rest (§5.2).
    std::optional<js::Value> const css = interpreter.get(js::Value::object(interpreter.global()), "CSS");
    if (!css || !css->is_object())
        return;
    for (Unit const& unit : units) {
        std::string const name = unit.name == "q" ? "Q" : unit.name == "hz" ? "Hz" : unit.name == "khz" ? "kHz" : std::string(unit.name);
        std::string const kept(unit.name);
        define_operation(interpreter, *css->as_object(), name, 1, [kept](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            std::optional<double> const number = interp.to_number(js::argument(args, 0));
            if (!number)
                return std::nullopt;
            return make_unit_value(internals_of(interp), *number, kept);
        });
    }
}

}
