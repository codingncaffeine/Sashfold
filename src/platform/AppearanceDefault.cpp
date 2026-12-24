#include "platform/Appearance.h"

// A platform whose settings are not read here: light, with motion.

namespace sashfold::platform {

void start_appearance_lookup(std::function<void()> changed)
{
    (void)changed;
}

Appearance appearance()
{
    return {};
}

}
