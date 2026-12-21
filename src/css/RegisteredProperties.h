#pragma once

// Registered custom properties (css-properties-values-api-1): @property
// rules and CSS.registerProperty() give a custom property a syntax, an
// initial value and whether it inherits. Its value is then computed as a
// value of that type (lengths in px, colors as rgb()), a value that does
// not match is invalid at computed-value time, and two values of a type
// that has an interpolation are mixed by it when they animate.

#include "core/Bitmap.h"
#include "css/LengthPercent.h"
#include "css/Parser.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace sashfold::dom {
class Document;
}

namespace sashfold::css {

// A <syntax> string (§5.1): `*`, or components joined by `|`, each a type
// name in angle brackets or an identifier, with `+` (a space-separated
// list) or `#` (a comma-separated one) after it.
struct SyntaxComponent {
    enum class Type : std::uint8_t {
        Angle,
        Color,
        CustomIdent,
        Image,
        Integer,
        Length,
        LengthPercentage,
        Number,
        Percentage,
        Resolution,
        String,
        Time,
        Url,
        TransformFunction,
        TransformList,
        Ident, // the identifier itself
    };
    Type type = Type::Length;
    std::string ident;
    char multiplier = 0; // 0, '+' or '#'
};

struct PropertySyntax {
    bool universal = true;
    std::vector<SyntaxComponent> components;
    std::string text; // as written, for the rule's object model
};

std::optional<PropertySyntax> parse_property_syntax(std::string_view text);

struct Registration {
    std::string name;
    PropertySyntax syntax;
    bool inherits = false;
    // The initial value, computed; none only for the universal syntax.
    std::optional<std::vector<ComponentValue>> initial;
    std::string initial_text; // as written
};

using Registrations = std::unordered_map<std::string, Registration>;

// How a value's parts are read in the element's context: the cascade's own
// readers, so that a registered length is what a length is anywhere.
struct ValueReaders {
    std::function<std::optional<LengthPercent>(ComponentValue const&, bool percent_too)> length;
    std::function<std::optional<double>(ComponentValue const&)> number;
    std::function<std::optional<double>(ComponentValue const&)> percentage;
    std::function<std::optional<Color>(ComponentValue const&)> color;
    std::function<std::optional<double>(ComponentValue const&)> angle; // degrees
    std::function<std::optional<double>(ComponentValue const&)> time; // ms
    float device_scale = 1; // device px per CSS px: the cascade's lengths are device px
};

// The computed value of `value` for the registration, or nullopt when it
// does not match the syntax.
std::optional<std::vector<ComponentValue>> compute_registered(
    PropertySyntax const& syntax, std::vector<ComponentValue> const& value, ValueReaders const& readers);

// Whether a value can be an initial value: nothing in it reads the element
// (a font-relative length, a var()) — §2.1 "computationally independent".
bool computationally_independent(std::vector<ComponentValue> const& value);

// A registration from an @property rule's descriptors, or nullopt for a
// rule that is not valid (§3).
std::optional<Registration> property_rule_registration(std::string const& name, std::vector<Declaration> const& descriptors,
    ValueReaders const& readers);

// `b` added to `a` (composite: add and accumulate); nullopt where they do not add.
std::optional<std::vector<ComponentValue>> add_registered(
    PropertySyntax const& syntax, std::vector<ComponentValue> const& a, std::vector<ComponentValue> const& b);

// Two computed values `a` toward `b` by `p`, as the syntax mixes them;
// nullopt where they do not mix (a discrete step).
std::optional<std::vector<ComponentValue>> interpolate_registered(
    PropertySyntax const& syntax, std::vector<ComponentValue> const& a, std::vector<ComponentValue> const& b, double p);

// The readers of a value with no element behind it (px as px): what an
// animation's keyframes are read with.
ValueReaders const& plain_value_readers();

// The registrations a document's scripts made (CSS.registerProperty), which
// win over its @property rules; and its version, which moves with each.
Registrations const* script_registrations(dom::Document const& document);
std::uint64_t script_registrations_version(dom::Document const& document);
// False when the name is taken already.
bool register_property(dom::Document& document, Registration registration);

// What every resolver of a document reads: the @property rules of its
// sheets under its scripts' registrations. Null while there are none.
// (Set by the resolver as it works, per thread.)
void set_registrations_in_force(std::shared_ptr<Registrations const> registrations);
std::shared_ptr<Registrations const> const& registrations_in_force();

}
