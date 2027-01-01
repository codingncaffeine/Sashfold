#pragma once

// Fetches carried out off the caller's thread, several at a time. A page
// names dozens of stylesheets, scripts and pictures, and fetched one after
// another each waits on the network while the rest wait on it; asked for
// together, on threads of their own, they take about as long as the slowest
// of them. What is asked for is a piece of work that ends in a FetchResult —
// the session's cache, connection pool and cookie jars, which such work
// shares, each keep a lock of their own.
//
// The answer is a ticket: asked for when it is wanted, waited on when it is
// not there yet, and taken once.

#include "net/Http.h"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace sashfold::net {

class FetchTicket {
public:
    // Whether the fetch has ended: take() will not wait.
    bool done() const;
    // Waits up to so many milliseconds for it to end; whether it has.
    bool wait_for(int milliseconds) const;
    // The result, waited for if need be. Once: a second call has nothing.
    FetchResult take();

    // For whoever carries a fetch out without a pool: its end, once (a second
    // one is dropped), and that it waits for somebody, which take() then
    // gives its thread's turn up for.
    void answer(FetchResult result);
    void set_aside(bool aside);
    // Called once it has ended, on the thread that ended it, or here and now
    // when it has already. Nothing of the ticket's is held meanwhile.
    void on_done(std::function<void()> call);

private:
    friend class FetchPool;
    mutable std::mutex m_mutex;
    mutable std::condition_variable m_ended;
    std::optional<FetchResult> m_result;
    bool m_done = false;
    std::vector<std::function<void()>> m_on_done;
    int m_aside = 0; // how many FetchPool::Asides its fetch is in
};

// Work for this thread to do while it waits in FetchTicket::take(): for a
// thread whose own work a fetch can be waiting on in turn (a shell with no
// threads for its pages, whose extensions answer for a request on the
// thread that waits for it). None by default.
void set_ticket_wait_work(std::function<void()> work);

// For a thread that others wait for while it works (a page's, which the
// window reads in place between its turns): how it lets them go on, and how
// it takes its turn back. Used where the wait may last as long as somebody
// likes, in FetchPool::Aside and in FetchTicket::take() of a fetch that is in
// one. None by default.
void set_thread_turn(std::function<void()> give_up, std::function<void()> take_back);

class FetchPool {
public:
    using Work = std::function<FetchResult()>;

    // No thread is started until the first piece of work arrives.
    explicit FetchPool(std::size_t threads = 8);
    // What is running is waited for (a fetch ends with its sockets'
    // timeouts at the latest); what has not started is dropped, its ticket
    // answered with an error.
    ~FetchPool();
    FetchPool(FetchPool const&) = delete;
    FetchPool& operator=(FetchPool const&) = delete;

    std::shared_ptr<FetchTicket> submit(Work work);

    // Called on a worker's thread each time a fetch ends: what wakes a loop
    // that sleeps until there is something to do. Set before the first
    // submit().
    void set_on_done(std::function<void()> wake) { m_wake = std::move(wake); }

    // While one of these lives, its thread waits for somebody (the reader,
    // who is asked to sign in) and not for the network. On a pool's thread,
    // the pool may start another in its place, so that what else was asked
    // for goes on. On a thread with a turn (set_thread_turn), the turn is
    // given up. Not to be made or ended with a lock held that whoever has
    // the turn meanwhile may want.
    class Aside {
    public:
        Aside();
        ~Aside();
        Aside(Aside const&) = delete;
        Aside& operator=(Aside const&) = delete;

    private:
        FetchPool* m_pool;
        bool m_gave_up = false; // this thread's turn
    };

    // On a pool's thread: answers the ticket of the fetch it is at work on
    // now, while the fetch goes on. What the fetch ends with is nobody's then.
    // For a request whose answer is known before its end is: a file that is
    // being saved. Any thread may call the function, once, while the fetch
    // is under way; on a thread of no pool it does nothing.
    static std::function<void(FetchResult)> early_answer();

    // Fetches asked for and not yet ended.
    std::size_t outstanding() const;

private:
    struct Job {
        Work work;
        std::shared_ptr<FetchTicket> ticket;
    };
    void run();
    void add_thread_if_wanted(); // with m_mutex held

    std::size_t m_thread_limit;
    mutable std::mutex m_mutex;
    std::condition_variable m_work_arrived;
    std::deque<Job> m_queue;
    std::vector<std::thread> m_threads;
    std::size_t m_waiting = 0; // threads in run()'s wait, woken or not
    std::size_t m_aside = 0;
    std::size_t m_outstanding = 0;
    bool m_stopping = false;
    std::function<void()> m_wake;
};

}
