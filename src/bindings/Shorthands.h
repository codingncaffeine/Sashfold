#pragma once

// What the object model needs of the shorthand properties (CSSOM §6.6.1,
// §6.7.2). A declaration block holds longhands: a shorthand's declaration
// is read as what it gives each of its longhands, and a block is written
// with a shorthand wherever one says what its longhands hold.

#include "css/Parser.h"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::bindings {

// What a shorthand's declaration gives each of its longhands: one
// declaration a longhand, with the shorthand's importance, in the order
// css::shorthand_longhands names them. A value that waits on a substitution
// gives every longhand an empty value (css-variables-1 §3.2, a pending
// substitution). nullopt for a name that is no shorthand, for a value the
// shorthand does not take, and for the few shorthands shared out elsewhere.
std::optional<std::vector<css::Declaration>> expand_shorthand(css::Declaration const& declaration);

// The shortest value of `shorthand` that says what its longhands hold;
// `value_of` gives a longhand's value as it is written, and is asked only
// for the longhands of `shorthand`. nullopt when no value says them all.
std::optional<std::string> shorthand_text(std::string_view shorthand,
    std::function<std::string(std::string_view)> const& value_of);

// The shorthands a longhand belongs to, the ones with the most longhands
// first; empty for a name no shorthand sets.
std::vector<std::string_view> const& shorthands_of(std::string_view longhand);

}
