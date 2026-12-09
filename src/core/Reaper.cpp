#include "core/Reaper.h"

#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace sashfold {

namespace {

struct Reaper {
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<std::shared_ptr<void const>> queue;

    Reaper()
    {
        std::thread([this] {
            std::vector<std::shared_ptr<void const>> taken;
            for (;;) {
                {
                    std::unique_lock lock(mutex);
                    wake.wait(lock, [this] { return !queue.empty(); });
                    taken.swap(queue);
                }
                taken.clear();
            }
        }).detach();
    }
};

Reaper& reaper()
{
    // Never destroyed: the thread outlives every static, and whatever is
    // still queued at exit goes with the process.
    static Reaper* const the = new Reaper();
    return *the;
}

}

void release_later(std::shared_ptr<void const> value)
{
    if (!value)
        return;
    Reaper& r = reaper();
    {
        std::lock_guard lock(r.mutex);
        r.queue.push_back(std::move(value));
    }
    r.wake.notify_one();
}

}
