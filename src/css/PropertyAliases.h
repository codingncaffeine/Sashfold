#pragma once

#include <optional>
#include <string_view>

namespace sashfold::css {

// The standard property a vendor-prefixed name is a plain alias of — the
// -webkit- names of the WHATWG Compatibility Standard (§4), and the two
// writing-mode ones Chrome reads, whose standard property this engine reads: the
// declaration is read as the standard one. None for any other name.
std::optional<std::string_view> property_alias_of(std::string_view name);

}
