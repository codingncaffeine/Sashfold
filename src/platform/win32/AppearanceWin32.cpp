#include "platform/Appearance.h"

// The look Windows is set to: the personalization key says whether programs
// are to be light, and the system parameters whether windows animate. Both
// are read once a second on a thread of their own, which is how a change
// made while the browser runs is followed.

#include <windows.h>

#include <atomic>
#include <chrono>
#include <thread>

namespace sashfold::platform {

namespace {

std::atomic<bool> g_dark { false };
std::atomic<bool> g_reduced { false };
std::atomic<bool> g_started { false };

Appearance read_now()
{
    Appearance now;
    DWORD light = 1;
    DWORD size = sizeof light;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
            RRF_RT_REG_DWORD, nullptr, &light, &size)
        == ERROR_SUCCESS)
        now.dark = light == 0;
    BOOL animates = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animates, 0))
        now.reduced_motion = animates == FALSE;
    return now;
}

}

void start_appearance_lookup(std::function<void()> changed)
{
    if (g_started.exchange(true))
        return;
    Appearance const first = read_now();
    g_dark.store(first.dark);
    g_reduced.store(first.reduced_motion);
    std::thread([changed = std::move(changed)] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            Appearance const now = read_now();
            if (now.dark == g_dark.load() && now.reduced_motion == g_reduced.load())
                continue;
            g_dark.store(now.dark);
            g_reduced.store(now.reduced_motion);
            if (changed)
                changed();
        }
    }).detach();
}

Appearance appearance()
{
    return { g_dark.load(), g_reduced.load() };
}

}
