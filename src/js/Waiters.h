#pragma once

// The process's waiter list (ECMAScript §25.4.3, WaiterList records, and
// the WebAssembly threads proposal's memory.atomic.wait/notify): agents
// blocked on an address of shared memory until another notifies it or
// their time runs out. One list for every agent of the process — a page,
// its workers, JavaScript's Atomics and wasm's atomic instructions alike —
// since they may share the memory and so the address.

#include <cstdint>
#include <atomic>
#include <functional>
#include <memory>

namespace sashfold::js::waiters {

enum class WaitResult : std::uint8_t { NotEqual, Ok, TimedOut };

// Blocks the calling thread on `address` unless `still_equal`, asked under
// the list's lock (so no notify can come between the check and the wait),
// says the memory changed. `timeout_ms` may be infinite.
WaitResult wait(void const* address, std::function<bool()> const& still_equal, double timeout_ms);

// Wakes up to `count` waiters on `address`, oldest first, the ones that
// wait asynchronously among them; how many woke.
std::uint32_t notify(void const* address, std::uint32_t count);

// An asynchronous waiter (Atomics.waitAsync): it takes its place in the
// list like a blocking one, and its agent asks at its checkpoints whether
// a notify has come (`notified`), from whatever thread.
struct AsyncWait {
    void const* address = nullptr;
    std::atomic<bool> notified { false };
};
// Null with `result` NotEqual when the memory changed (asked under the lock).
std::shared_ptr<AsyncWait> enqueue_async(void const* address, std::function<bool()> const& still_equal);
// Its time ran out: taken off the list, unless a notify already took it
// (false then: it was woken).
bool cancel_async(std::shared_ptr<AsyncWait> const&);

} // namespace sashfold::js::waiters
