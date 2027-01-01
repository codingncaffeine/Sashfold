#pragma once

// The idle API: whether someone is at the computer (platform/Presence.h),
// for the extensions that ask for it — a password manager that locks itself
// when nobody is. Each says after how long without use it counts as idle,
// and is told when it becomes so, when the screen is locked, and when
// someone is back.

#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace sashfold {
class JsonValue;
}

namespace sashfold::ext {

struct ApiAnswer;
class Bus;

class Idle {
public:
    explicit Idle(Bus& bus);
    ~Idle();

    // "queryState" {seconds}: "active", "idle" or "locked". "watch"
    // {seconds?}: the extension is told of every change from now on, by that
    // interval when it gives one.
    ApiAnswer call(std::string const& extension, std::string_view verb, JsonValue const& args);
    // Tells each extension that watches what has changed for it since it was
    // last told. The thread does it as the changes come; a script that said
    // what the system would does it at once.
    void tell();

private:
    void follow();

    struct Watch {
        double seconds = 60;
        std::string told;
    };
    Bus& m_bus;
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::map<std::string, Watch, std::less<>> m_watches;
    bool m_moved = false;
    bool m_ending = false;
    std::thread m_thread; // from the first watch on
};

}
