#pragma once

#include <cstdlib>

namespace sashfold::tests {

// A run of web pages is never heard: whatever asks for the machine's
// speakers past HostHooks::open_audio finds no sound server, and a server
// named from outside is given silence.
inline void silence_this_process()
{
#ifdef _WIN32
    if (std::getenv("PULSE_SERVER") == nullptr)
        _putenv_s("PULSE_SERVER", "unix:/nonexistent/sashfold-test");
    _putenv_s("SASHFOLD_MEDIA_SILENT", "1");
#else
    setenv("PULSE_SERVER", "unix:/nonexistent/sashfold-test", 0);
    setenv("SASHFOLD_MEDIA_SILENT", "1", 1);
#endif
}

}
