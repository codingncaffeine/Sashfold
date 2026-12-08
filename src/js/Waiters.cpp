#include "js/Waiters.h"

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <list>
#include <mutex>

namespace sashfold::js::waiters {

namespace {

struct Waiter {
    void const* address = nullptr;
    std::condition_variable wake;
    bool notified = false;
    std::shared_ptr<AsyncWait> async; // set for an asynchronous waiter, which owns this record
};

std::mutex& lock()
{
    static std::mutex m;
    return m;
}

// In the order the waiters came: notify wakes the oldest first.
std::list<Waiter*>& list()
{
    static std::list<Waiter*> l;
    return l;
}

} // namespace

WaitResult wait(void const* address, std::function<bool()> const& still_equal, double timeout_ms)
{
    std::unique_lock held(lock());
    if (!still_equal())
        return WaitResult::NotEqual;
    Waiter self;
    self.address = address;
    auto const at = list().insert(list().end(), &self);
    if (std::isinf(timeout_ms) && timeout_ms > 0) {
        self.wake.wait(held, [&] { return self.notified; });
    } else {
        double const ms = std::max(0.0, timeout_ms);
        auto const until = std::chrono::steady_clock::now() + std::chrono::duration<double, std::milli>(ms);
        self.wake.wait_until(held, until, [&] { return self.notified; });
    }
    if (self.notified)
        return WaitResult::Ok;
    list().erase(at);
    return WaitResult::TimedOut;
}

std::uint32_t notify(void const* address, std::uint32_t count)
{
    std::lock_guard held(lock());
    std::uint32_t woken = 0;
    for (auto it = list().begin(); it != list().end() && woken < count;) {
        Waiter* w = *it;
        if (w->address != address) {
            ++it;
            continue;
        }
        it = list().erase(it);
        w->notified = true;
        if (w->async) {
            w->async->notified.store(true);
            delete w;
        } else {
            w->wake.notify_one();
        }
        ++woken;
    }
    return woken;
}

std::shared_ptr<AsyncWait> enqueue_async(void const* address, std::function<bool()> const& still_equal)
{
    std::lock_guard held(lock());
    if (!still_equal())
        return nullptr;
    auto async = std::make_shared<AsyncWait>();
    async->address = address;
    auto* w = new Waiter;
    w->address = address;
    w->async = async;
    list().push_back(w);
    return async;
}

bool cancel_async(std::shared_ptr<AsyncWait> const& async)
{
    std::lock_guard held(lock());
    if (async->notified.load())
        return false;
    for (auto it = list().begin(); it != list().end(); ++it) {
        if ((*it)->async == async) {
            delete *it;
            list().erase(it);
            return true;
        }
    }
    return false;
}

} // namespace sashfold::js::waiters
