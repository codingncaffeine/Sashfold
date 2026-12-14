#pragma once

// Lengths that only layout can work out: min(), max(), clamp(), round() and
// the like with a percentage on one side and a length on the other
// (css-values-4 §10). Which is larger depends on what the percentage is of,
// so the expression is kept and worked when that is known.
//
// Expressions are kept once each in a table that only grows, named by
// number: a LengthPercent stays a few plain bytes, two equal expressions
// have equal numbers, and reading one takes no lock.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::css {

// The functions that work a value out of others: calc(), min(), round(),
// sin() and the rest, by a name in any case.
bool is_math_function(std::string_view name);

struct LengthExpression {
    enum class Op : std::uint8_t {
        Leaf, // px + percent of the base
        Sum,
        Scale, // the one argument times `factor`
        Min,
        Max,
        RoundNearest, // the first to a multiple of the second
        RoundUp,
        RoundDown,
        RoundToZero,
        Mod,
        Rem,
        Abs,
        Hypot,
    };
    Op op = Op::Leaf;
    float px = 0;
    float percent = 0;
    float factor = 1;
    std::vector<std::uint32_t> arguments = {};
    bool operator==(LengthExpression const&) const = default;
};

// The number of an expression, never 0; nullopt when the table is full.
std::optional<std::uint32_t> keep_expression(LengthExpression expression);

// Its value in px, percentages taken of `base`.
float resolve_expression(std::uint32_t expression, float base);

// As CSS writes it, the px of a leaf written by `px`.
std::string expression_text(std::uint32_t expression, std::function<std::string(float)> const& px,
    std::function<std::string(float)> const& number);

// The same operators on two plain numbers.
float apply_rounding(LengthExpression::Op op, float value, float step);

}
