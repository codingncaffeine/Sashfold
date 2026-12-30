#pragma once

#include "dom/Dom.h"

// An element's directionality (HTML §3.2.6.4): which way its text runs as its
// markup says, whatever its style's `direction` is. What :dir() matches, what
// dirname sends, and where dir=auto gets its direction.

namespace sashfold::dom {

enum class Directionality : std::uint8_t { Ltr, Rtl };

// What an HTML element's dir attribute says; None when it has none, when its
// value is none of the keywords, and for an element of another namespace.
enum class DirState : std::uint8_t { None, Ltr, Rtl, Auto };
DirState dir_state(Element const&);

// Whether the direction is read from what the element holds: dir=auto, and a
// bdi whose dir says nothing.
bool reads_direction_from_content(Element const&);

Directionality directionality(Element const&);

}
