#include "platform/Presence.h"

#include <chrono>
#include <mutex>
#include <optional>
#include <utility>

namespace sashfold::platform {

namespace {

using Clock = std::chrono::steady_clock;

struct State {
    std::mutex mutex;
    bool locked = false;
    std::optional<Clock::time_point> last_used; // none while it is in use
    std::mutex listener_mutex; // held while the listener runs
    std::function<void()> listener;
};

State& state()
{
    // Never destroyed: a thread that follows the desktop may outlive main.
    static auto* const kept = new State;
    return *kept;
}

void tell()
{
    State& s = state();
    std::lock_guard<std::mutex> const lock(s.listener_mutex);
    if (s.listener)
        s.listener();
}

}

Presence presence()
{
    State& s = state();
    std::lock_guard<std::mutex> const lock(s.mutex);
    return { s.locked, s.last_used ? std::chrono::duration<double, std::milli>(Clock::now() - *s.last_used).count() : 0 };
}

void set_unused(double unused_ms)
{
    State& s = state();
    {
        std::lock_guard<std::mutex> const lock(s.mutex);
        if (unused_ms <= 0 && !s.last_used)
            return;
        if (unused_ms > 0)
            s.last_used = Clock::now() - std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(unused_ms));
        else
            s.last_used.reset();
    }
    tell();
}

void set_locked(bool locked)
{
    State& s = state();
    {
        std::lock_guard<std::mutex> const lock(s.mutex);
        if (std::exchange(s.locked, locked) == locked)
            return;
    }
    tell();
}

void set_presence_listener(std::function<void()> changed)
{
    State& s = state();
    std::lock_guard<std::mutex> const lock(s.listener_mutex);
    s.listener = std::move(changed);
}

}
