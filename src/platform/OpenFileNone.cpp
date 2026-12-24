// No way to hand a file to the desktop is written for this system.
#include "platform/OpenFile.h"

namespace sashfold::platform {

void open_with_desktop(std::string, OpenAs, std::function<void(bool taken)> done)
{
    if (done)
        done(false);
}

}
