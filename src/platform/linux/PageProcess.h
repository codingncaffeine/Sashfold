#pragma once

// A process for a page of the web, and what the two processes say to each
// other through.
//
// The page's process is split off from one that was itself split off as the
// browser started, before it had a second thread, a window or a profile: so it
// begins holding nothing of the reader's. Before it hears the first word about
// a page it gives up the files, the network and the other processes for good
// (confine_page). All it has is the pipe it was given.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace sashfold::platform {

// An open file, closed with this.
class Descriptor {
public:
    Descriptor() = default;
    explicit Descriptor(int file)
        : m_file(file)
    {
    }
    Descriptor(Descriptor&& other) noexcept
        : m_file(other.release())
    {
    }
    Descriptor& operator=(Descriptor&& other) noexcept;
    ~Descriptor();

    int get() const { return m_file; }
    int release() { return std::exchange(m_file, -1); }

private:
    int m_file = -1;
};

// One end of a line to another process. Messages arrive whole and in the order
// they were sent, each with the open files that were sent beside it.
class MessagePipe {
public:
    struct Message {
        std::vector<std::uint8_t> bytes;
        std::vector<Descriptor> files;
    };
    // The longest message, and the most files beside one: an end that is sent
    // more than that is being lied to, and is over.
    static constexpr std::size_t longest_message = std::size_t { 1 } << 30;
    static constexpr std::size_t most_files = 64;
    // What may wait for an end that does not read before it is given up.
    static constexpr std::size_t most_waiting = std::size_t { 1 } << 30;

    // The two ends; none where the system has no more files to give.
    static std::optional<std::pair<Descriptor, Descriptor>> ends();

    explicit MessagePipe(Descriptor end);
    // Nobody may be in receive() any more.
    ~MessagePipe();
    MessagePipe(MessagePipe const&) = delete;
    MessagePipe& operator=(MessagePipe const&) = delete;

    // From any thread, and never waited for: what the other end has no room
    // for now is sent from a thread of the pipe's own when it has. The files
    // stay the caller's. False once the pipe is over.
    bool send(std::span<std::uint8_t const> bytes, std::span<int const> files = {});
    // The next message, waited for, on one thread at a time; none once the
    // pipe is over, because the other end is gone, this one was ended, or what
    // came was no message.
    std::optional<Message> receive();
    // Ends it for both sides, from any thread: a receive() that waits returns.
    void end();

private:
    struct State;
    std::unique_ptr<State> m_state;
};

// A page's process, from the window's side.
class PageProcess {
public:
    virtual ~PageProcess() = default; // ends the process, if it still runs
    virtual MessagePipe& pipe() = 0;
    virtual pid_t number() const = 0;
};

// Whether this system can keep a page's process from everything confine_page
// says. Without that there is no use in having one.
bool page_processes_possible(std::string* why_not = nullptr);
// Splits off the process that page processes come from. `page` is what each of
// them does, and its process ends when that returns. `readable`: the files and
// folders they may read beside the system's own libraries (the fonts). `ready`
// is done once before the first of them, in the process they are copies of:
// what it leaves in memory they all have, so it may hold no secret and no
// randomness, and may leave no thread. Called once, with one thread running.
bool split_off_page_starter(std::function<void(MessagePipe&)> page, std::vector<std::string> readable, std::function<void()> ready = {});
// Null where there is none to be had.
std::unique_ptr<PageProcess> start_page_process();

// Gives up, for good and on every thread: every file but the system's
// libraries, the graphics card's and `readable` (to be read, and the card's
// devices to be written); every socket; starting programs; and signaling any
// process but this one. Files and pipes that are open already stay so.
bool confine_page(std::vector<std::string> const& readable, std::string* why_not = nullptr);

}
