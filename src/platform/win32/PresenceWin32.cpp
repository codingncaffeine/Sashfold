#include "platform/Presence.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

namespace sashfold::platform {

namespace {

std::atomic<bool> g_allowed = false;
std::atomic<bool> g_following = false;

// The desktop that has the input cannot be opened while the screen is locked.
bool screen_locked()
{
    HDESK const desktop = OpenInputDesktop(0, FALSE, DESKTOP_SWITCHDESKTOP);
    if (desktop == nullptr)
        return true;
    bool const shown = SwitchDesktop(desktop) != 0;
    CloseDesktop(desktop);
    return !shown;
}

void follow()
{
    constexpr DWORD soonest = 15000;
    for (;;) {
        LASTINPUTINFO last {};
        last.cbSize = sizeof(last);
        DWORD const unused = GetLastInputInfo(&last) ? GetTickCount() - last.dwTime : 0;
        set_unused(unused >= soonest ? static_cast<double>(unused) : 0);
        set_locked(screen_locked());
        std::this_thread::sleep_for(std::chrono::seconds(unused >= soonest ? 1 : 3));
    }
}

}

void allow_following_presence()
{
    g_allowed = true;
}

void follow_presence()
{
    if (g_allowed && !g_following.exchange(true))
        std::thread(follow).detach();
}

}
