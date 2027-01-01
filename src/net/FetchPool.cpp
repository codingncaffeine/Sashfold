#include "net/FetchPool.h"

#include "net/RequestOwner.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace sashfold::net {

bool FetchTicket::done() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_done;
}

bool FetchTicket::wait_for(int milliseconds) const
{
    std::unique_lock<std::mutex> lock(m_mutex);
    return m_ended.wait_for(lock, std::chrono::milliseconds(milliseconds), [this] { return m_done; });
}

namespace {
thread_local std::function<void()> t_while_waiting;
thread_local FetchPool* t_pool = nullptr; // whose thread this is
thread_local FetchTicket* t_ticket = nullptr; // what a pool's thread is at work on
struct Turn {
    std::function<void()> give_up;
    std::function<void()> take_back;
    bool given_up = false;
};
thread_local Turn t_turn;
// Whether it was this thread's to give up, and has been.
bool give_up_turn()
{
    if (!t_turn.give_up || t_turn.given_up)
        return false;
    t_turn.given_up = true;
    t_turn.give_up();
    return true;
}
void take_turn_back()
{
    t_turn.take_back();
    t_turn.given_up = false;
}
// The most threads that stand in for ones set aside.
constexpr std::size_t most_aside = 32;
}

void set_ticket_wait_work(std::function<void()> work)
{
    t_while_waiting = std::move(work);
}

void set_thread_turn(std::function<void()> give_up, std::function<void()> take_back)
{
    t_turn = Turn { std::move(give_up), std::move(take_back), false };
}

FetchResult FetchTicket::take()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (t_while_waiting) {
        // This thread has work that a fetch may be waiting on: done between
        // short waits, so that neither waits on the other forever.
        while (!m_done) {
            if (m_ended.wait_for(lock, std::chrono::milliseconds(2), [this] { return m_done; }))
                break;
            lock.unlock();
            t_while_waiting();
            lock.lock();
        }
    }
    m_ended.wait(lock, [this] { return m_done || (m_aside > 0 && t_turn.give_up && !t_turn.given_up); });
    if (!m_done) {
        // It waits for somebody, who may need what waits for this thread.
        lock.unlock();
        bool const gave_up = give_up_turn();
        lock.lock();
        m_ended.wait(lock, [this] { return m_done; });
        lock.unlock();
        if (gave_up)
            take_turn_back();
        lock.lock();
    }
    if (!m_result)
        return { std::nullopt, "the fetch's result was taken already" };
    FetchResult result = std::move(*m_result);
    m_result.reset();
    return result;
}

void FetchTicket::answer(FetchResult result)
{
    std::vector<std::function<void()>> calls;
    {
        // (Told with the lock held: whoever waits may be the last to hold
        // the ticket but for the thread at work on it.)
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_done)
            return;
        m_result = std::move(result);
        m_done = true;
        calls.swap(m_on_done);
        m_ended.notify_all();
    }
    for (std::function<void()> const& call : calls)
        call();
}

void FetchTicket::set_aside(bool aside)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_aside += aside ? 1 : -1;
    m_ended.notify_all();
}

void FetchTicket::on_done(std::function<void()> call)
{
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (!m_done) {
            m_on_done.push_back(std::move(call));
            return;
        }
    }
    call();
}

FetchPool::FetchPool(std::size_t threads)
    : m_thread_limit(threads == 0 ? 1 : threads)
{
}

FetchPool::~FetchPool()
{
    std::deque<Job> dropped;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_stopping = true;
        dropped.swap(m_queue);
        m_outstanding -= dropped.size();
    }
    m_work_arrived.notify_all();
    for (Job& job : dropped)
        job.ticket->answer({ std::nullopt, "the session ended before the fetch began" });
    for (std::thread& thread : m_threads)
        thread.join();
}

std::shared_ptr<FetchTicket> FetchPool::submit(Work work)
{
    auto ticket = std::make_shared<FetchTicket>();
    // The work is done for whoever asked for it (net/RequestOwner.h).
    if (RequestOwner const owner = current_request_owner(); owner.known()) {
        work = [owner, work = std::move(work)] {
            RequestOwnerScope const scope(owner);
            return work();
        };
    }
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_queue.push_back(Job { std::move(work), ticket });
        ++m_outstanding;
        add_thread_if_wanted();
    }
    m_work_arrived.notify_one();
    return ticket;
}

// A thread for what was asked for when there is more work waiting than
// threads waiting for work, and the limit allows another. Counted against
// the queue, not against "is anyone idle": a thread that has been woken for
// the piece before this one still counts as waiting until it has the lock
// again, and that piece is still in the queue.
void FetchPool::add_thread_if_wanted()
{
    if (!m_stopping && m_queue.size() > m_waiting && m_threads.size() < m_thread_limit + std::min(m_aside, most_aside))
        m_threads.emplace_back([this] { run(); });
}

FetchPool::Aside::Aside()
    : m_pool(t_pool)
{
    if (!m_pool) {
        m_gave_up = give_up_turn();
        return;
    }
    if (t_ticket)
        t_ticket->set_aside(true);
    std::lock_guard<std::mutex> const lock(m_pool->m_mutex);
    ++m_pool->m_aside;
    m_pool->add_thread_if_wanted();
}

FetchPool::Aside::~Aside()
{
    if (!m_pool) {
        if (m_gave_up)
            take_turn_back();
        return;
    }
    if (t_ticket)
        t_ticket->set_aside(false);
    std::lock_guard<std::mutex> const lock(m_pool->m_mutex);
    --m_pool->m_aside;
}

std::size_t FetchPool::outstanding() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_outstanding;
}

std::function<void(FetchResult)> FetchPool::early_answer()
{
    return [ticket = t_ticket](FetchResult result) {
        if (ticket)
            ticket->answer(std::move(result));
    };
}

void FetchPool::run()
{
    t_pool = this;
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            ++m_waiting;
            m_work_arrived.wait(lock, [this] { return m_stopping || !m_queue.empty(); });
            --m_waiting;
            if (m_queue.empty())
                return; // stopping, and nothing left to take
            job = std::move(m_queue.front());
            m_queue.pop_front();
        }
        t_ticket = job.ticket.get();
        FetchResult result = job.work();
        t_ticket = nullptr;
        job.ticket->answer(std::move(result));
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            --m_outstanding;
        }
        if (m_wake)
            m_wake();
    }
}

}
