#pragma once

// Specified values as CSSOM writes them back where that is not as they
// were written: math functions simplified (css-values-4 §10.10, §10.13) and
// basic shapes in their canonical form (css-shapes-1 §3.2).

#include "css/Parser.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::bindings {

// Whether a function's name is one of the math functions.
bool is_math_function(std::string_view name);

// A math function simplified and written as a specified value: absolute
// units folded into the canonical one, like terms summed, the terms of a
// sum in their order. nullopt when it holds something that cannot be read
// here (a var(), an unknown unit), which is then written as it stands.
std::optional<std::string> math_function_text(css::FunctionValue const& call);

// The value of shape-outside, clip-path or offset-path with its basic
// shapes canonical; `as_written` writes one component value. nullopt when
// there is no basic shape in it this reads.
std::optional<std::string> basic_shape_value_text(std::vector<css::ComponentValue> const& values,
    std::function<std::string(css::ComponentValue const&)> const& as_written);

// A <position> that is the whole of a value (object-position), the
// horizontal part first; nullopt when the values are not one.
std::optional<std::string> position_value_text(std::vector<css::ComponentValue> const& values,
    std::function<std::string(css::ComponentValue const&)> const& as_written);

// A list of images (background-image and its kin) with each gradient in
// its canonical form (css-images-4 §3): the color interpolation method
// after the direction or the shape and left out where it is what the stops
// would have had anyway, a position with its horizontal part first.
// nullopt when nothing in the value is written any other way than it was.
std::optional<std::string> image_list_text(std::vector<css::ComponentValue> const& values,
    std::function<std::string(css::ComponentValue const&)> const& as_written);

}
