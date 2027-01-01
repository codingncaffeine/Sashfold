#pragma once

// What the desktop portal's file chooser answered (FileChooserPortal.cpp).

#include "platform/linux/DBus.h"

#include <string>
#include <vector>

namespace sashfold::platform {

// The paths a request's Response names; none when it was called off, or is
// another kind of request's.
std::vector<std::string> paths_chosen(dbus::Message const& response);

}
