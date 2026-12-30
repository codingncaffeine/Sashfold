#pragma once

// What ends the requests made for something once that is gone: for a page
// that was left, a frame that was taken out, a load another took the place
// of. Whoever makes the requests names it (net/RequestOwner.h); whoever
// carries one out says how it is cut short while it waits for the network.

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace sashfold::net {

// What a request ends with that was cut short.
inline constexpr char const* aborted = "aborted";

class Stopper {
public:
    // How one request is cut short, for as long as this lives: `cut` is
    // called at most once, on the thread that stops it, or at once when it
    // has been stopped already. It may not call back into the stopper.
    class Cut {
    public:
        Cut(std::shared_ptr<Stopper> stopper, std::function<void()> cut)
            : m_stopper(std::move(stopper))
            , m_cut(std::move(cut))
        {
            if (!m_stopper)
                return;
            std::lock_guard<std::mutex> const lock(m_stopper->m_mutex);
            m_stopper->m_cuts.push_back(this);
            if (m_stopper->m_stopped)
                run();
        }
        ~Cut()
        {
            if (!m_stopper)
                return;
            std::lock_guard<std::mutex> const lock(m_stopper->m_mutex);
            std::erase(m_stopper->m_cuts, this);
        }
        Cut(Cut const&) = delete;
        Cut& operator=(Cut const&) = delete;
        // Whether it was cut short.
        bool done() const { return m_done.load(); }

    private:
        friend class Stopper;
        void run()
        {
            if (!m_done.exchange(true))
                m_cut();
        }
        std::shared_ptr<Stopper> m_stopper;
        std::function<void()> m_cut;
        std::atomic<bool> m_done { false };
    };

    // Ends what is under way, and whatever begins after.
    void stop()
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_let_be)
            return;
        m_stopped = true;
        for (Cut* const one : m_cuts)
            one->run();
    }
    // Ends what is under way alone: the reader stopped the page, which stays.
    void stop_what_runs()
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_let_be)
            return;
        for (Cut* const one : m_cuts)
            one->run();
    }
    // Nothing is stopped from now on: a load that turned out to be a file is
    // the downloads' to end, and no longer the tab's.
    void let_be()
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_let_be = true;
    }
    bool stopped() const
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return m_stopped;
    }

private:
    mutable std::mutex m_mutex;
    std::vector<Cut*> m_cuts;
    bool m_stopped = false;
    bool m_let_be = false;
};

// Held by what the requests are made for, and by nothing else: they stop
// when it goes.
class StopWhenGone {
public:
    StopWhenGone() = default;
    ~StopWhenGone() { m_stopper->stop(); }
    StopWhenGone(StopWhenGone const&) = delete;
    StopWhenGone& operator=(StopWhenGone const&) = delete;
    std::shared_ptr<Stopper> const& stopper() const { return m_stopper; }

private:
    std::shared_ptr<Stopper> m_stopper = std::make_shared<Stopper>();
};

}
