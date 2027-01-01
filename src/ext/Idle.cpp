#include "ext/Idle.h"

#include "core/Json.h"
#include "ext/Api.h"
#include "ext/Bus.h"
#include "platform/Presence.h"

#include <algorithm>
#include <chrono>
#include <utility>
#include <vector>

namespace sashfold::ext {

namespace {

// Both browsers take no less than fifteen seconds, which is also the
// soonest the system says anything.
constexpr double least_seconds = 15;
constexpr double most_seconds = 1e7;

char const* state_by(double seconds)
{
    platform::Presence const now = platform::presence();
    return now.locked ? "locked" : now.unused_ms >= seconds * 1000 ? "idle" : "active";
}

}

Idle::Idle(Bus& bus)
    : m_bus(bus)
{
}

Idle::~Idle()
{
    if (!m_thread.joinable())
        return;
    platform::set_presence_listener(nullptr);
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_ending = true;
    }
    m_changed.notify_all();
    m_thread.join();
}

ApiAnswer Idle::call(std::string const& extension, std::string_view verb, JsonValue const& args)
{
    JsonValue const* const asked = args.get("seconds");
    bool const given = asked != nullptr && asked->is_number();
    double const seconds = given ? std::clamp(asked->as_number(), least_seconds, most_seconds) : 60;
    platform::follow_presence();
    ApiAnswer answer;
    if (verb == "queryState") {
        answer.json = json_quoted(state_by(seconds));
        return answer;
    }
    if (verb != "watch") {
        answer.error = "idle." + std::string(verb) + " is not supported yet.";
        return answer;
    }
    bool first = false;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        auto const [watch, fresh] = m_watches.try_emplace(extension);
        if (given)
            watch->second.seconds = seconds;
        if (fresh)
            watch->second.told = state_by(watch->second.seconds);
        first = !m_thread.joinable();
        if (first)
            m_thread = std::thread([this] { follow(); });
    }
    auto const look = [this] {
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            m_moved = true;
        }
        m_changed.notify_all();
    };
    // (Not under our lock: the listener takes it under the presence's.)
    if (first)
        platform::set_presence_listener(look);
    look();
    return answer;
}

void Idle::tell()
{
    std::vector<std::pair<std::string, std::string>> changes;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        for (auto& [extension, watch] : m_watches) {
            std::string now = state_by(watch.seconds);
            if (now != watch.told)
                changes.emplace_back(extension, watch.told = std::move(now));
        }
    }
    for (auto const& [extension, state] : changes)
        m_bus.post_all(extension, "{\"type\":\"event\",\"name\":\"idle.onStateChanged\",\"args\":[" + json_quoted(state) + "]}",
            [](Context const& context) { return context.kind != ContextKind::Content; });
}

void Idle::follow()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    while (!m_ending) {
        m_moved = false;
        lock.unlock();
        tell();
        lock.lock();
        // Until something changes, or an interval runs out.
        platform::Presence const now = platform::presence();
        double soonest_ms = -1;
        if (now.unused_ms > 0 && !now.locked) {
            for (auto const& [extension, watch] : m_watches) {
                double const left = watch.seconds * 1000 - now.unused_ms;
                if (left > 0 && (soonest_ms < 0 || left < soonest_ms))
                    soonest_ms = left;
            }
        }
        auto const woken = [this] { return m_moved || m_ending; };
        if (soonest_ms < 0)
            m_changed.wait(lock, woken);
        else
            m_changed.wait_for(lock, std::chrono::duration<double, std::milli>(soonest_ms + 1), woken);
    }
}

}
