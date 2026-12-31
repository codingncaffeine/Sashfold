#pragma once

// One client's connection to the sound server: the socket it is on, the
// packets on their way each way, and the greeting every client begins with.
// Playing (AudioPulse.cpp) and recording (CapturePulse.cpp) both speak
// through one. Used from one thread at a time; nothing here takes a lock.

#include "platform/PulseProtocol.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::platform::pulse {

// Where the server listens: what the environment names, else the socket in
// this session's runtime directory. Empty when there is neither.
std::string server_path();

struct Packet {
    Header header;
    std::vector<std::uint8_t> payload;
};

class Connection {
public:
    // `wake` is an eventfd that ends a wait early, or none (-1); it stays
    // the caller's.
    explicit Connection(int wake = -1)
        : m_wake(wake)
    {
    }
    ~Connection() { close(); }
    Connection(Connection const&) = delete;
    Connection& operator=(Connection const&) = delete;

    // Each is false once something has gone wrong, which error() then says.
    bool open();
    // The secret, the versions, and what a mixer is to call this client.
    // Gives up when `stop` turns true or the time has passed.
    bool greet(std::string const& name, std::string const& role, std::atomic<bool> const* stop, std::chrono::milliseconds longest);
    void close();

    std::uint32_t next_serial() { return m_serial++; }
    void send(std::vector<std::uint8_t> const& packet);
    bool flush(); // writes what the socket will take
    bool receive(int wait_ms); // waits for the socket or a wake, and reads what came
    std::optional<Packet> next(); // one whole packet out of what has arrived
    // Waits for the reply to a request, the command and the serial taken off
    // it. Whatever else arrives meanwhile is let go.
    std::optional<std::vector<std::uint8_t>> reply_to(std::uint32_t serial, std::atomic<bool> const* stop, std::chrono::milliseconds longest);

    std::string const& error() const { return m_error; }
    int descriptor() const { return m_socket; } // to wait on along with something else

private:
    bool fail(std::string why);

    int m_socket = -1;
    int m_wake;
    std::vector<std::uint8_t> m_incoming;
    std::vector<std::uint8_t> m_outgoing;
    std::uint32_t m_serial = 0;
    std::string m_error;
};

}
