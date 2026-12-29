#pragma once

// What an extension asks to be allowed to do, in the words a reader is
// shown before adding it: one line for the sites it reads and changes, and
// one for each permission that reaches beyond its own pages. A permission
// that reaches nowhere a reader would mind (storage, alarms, its own menu
// entries) has no line, as in both stores.

#include "ext/Manifest.h"

#include <string>
#include <vector>

namespace sashfold::ext {

std::vector<std::string> permission_warnings(Manifest const& manifest);

}
