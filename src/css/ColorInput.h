#pragma once

// The value of a color well (HTML §4.10.5.1.14): any color CSS writes, kept
// as the well writes one — #rrggbb, or a color() where the control takes
// transparency or the wider display-p3 space.

#include <string>
#include <string_view>

namespace sashfold::css {

// Text that is no color is opaque black.
std::string color_well_value(std::string_view text, bool alpha, bool display_p3);

}
