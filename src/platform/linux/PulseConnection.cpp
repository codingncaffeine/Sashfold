#include "platform/linux/PulseConnection.h"

#include "platform/linux/Doorkeeper.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace sashfold::platform::pulse {

namespace {

std::string environment(char const* name)
{
    char const* const value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
}

// The secret every client of this session shares with the server. Without
// one it is zeros: a server that knows the user by the socket asks for no
// secret, but some refuse a greeting whose secret is not of its full length.
std::vector<std::uint8_t> read_cookie()
{
    std::vector<std::uint8_t> cookie(256);
    std::string path = environment("PULSE_COOKIE");
    if (path.empty())
        path = environment("HOME") + "/.config/pulse/cookie";
    int const fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return cookie;
    if (::read(fd, cookie.data(), cookie.size()) != static_cast<ssize_t>(cookie.size()))
        cookie.assign(cookie.size(), 0);
    ::close(fd);
    return cookie;
}

}

std::string server_path()
{
    std::string named = environment("PULSE_SERVER");
    if (!named.empty()) {
        // "unix:/path", or a bare path. Anything else (a host for the
        // network transport) is not ours to speak.
        if (named.starts_with("unix:"))
            named = named.substr(5);
        if (!named.empty() && named.front() == '/')
            return named.substr(0, named.find(' '));
        return {};
    }
    std::string const runtime = environment("XDG_RUNTIME_DIR");
    if (runtime.empty())
        return {};
    return runtime + "/pulse/native";
}

bool Connection::fail(std::string why)
{
    if (m_error.empty())
        m_error = std::move(why);
    return false;
}

void Connection::close()
{
    if (m_socket >= 0)
        ::close(std::exchange(m_socket, -1));
}

bool Connection::open()
{
    std::string const path = server_path();
    if (path.empty())
        return fail("no sound server socket is named by the environment");
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    if (path.size() + 1 > sizeof address.sun_path)
        return fail("the sound server's socket path is too long");
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    bool const by_keeper = doorkeeper::there();
    m_socket = by_keeper ? doorkeeper::open(doorkeeper::Door::Sound) : ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (m_socket < 0)
        return fail(by_keeper ? "the sound server did not answer at " + path : "no socket for the sound server: " + std::string(std::strerror(errno)));
    if (!by_keeper && ::connect(m_socket, reinterpret_cast<sockaddr const*>(&address), sizeof address) != 0)
        return fail("the sound server did not answer at " + path + ": " + std::string(std::strerror(errno)));
    int const flags = ::fcntl(m_socket, F_GETFL, 0);
    ::fcntl(m_socket, F_SETFL, flags | O_NONBLOCK);
    return true;
}

void Connection::send(std::vector<std::uint8_t> const& packet)
{
    m_outgoing.insert(m_outgoing.end(), packet.begin(), packet.end());
}

bool Connection::flush()
{
    while (!m_outgoing.empty()) {
        ssize_t const written = ::send(m_socket, m_outgoing.data(), m_outgoing.size(), MSG_NOSIGNAL);
        if (written > 0) {
            m_outgoing.erase(m_outgoing.begin(), m_outgoing.begin() + written);
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;
        return fail("the sound server stopped listening: " + std::string(std::strerror(errno)));
    }
    return true;
}

std::optional<Packet> Connection::next()
{
    std::optional<Header> const header = read_header(m_incoming);
    if (!header || m_incoming.size() < header_size + header->length)
        return std::nullopt;
    Packet packet;
    packet.header = *header;
    auto const end = m_incoming.begin() + static_cast<std::ptrdiff_t>(header_size + header->length);
    packet.payload.assign(m_incoming.begin() + header_size, end);
    m_incoming.erase(m_incoming.begin(), end);
    return packet;
}

bool Connection::receive(int wait_ms)
{
    pollfd fds[2] {};
    fds[0].fd = m_socket;
    fds[0].events = static_cast<short>(POLLIN | (m_outgoing.empty() ? 0 : POLLOUT));
    fds[1].fd = m_wake;
    fds[1].events = POLLIN;
    int const ready = ::poll(fds, m_wake >= 0 ? 2 : 1, wait_ms);
    if (ready < 0) {
        if (errno == EINTR)
            return true;
        return fail("the sound server's socket failed: " + std::string(std::strerror(errno)));
    }
    if (m_wake >= 0 && (fds[1].revents & POLLIN) != 0) {
        std::uint64_t counter = 0;
        [[maybe_unused]] ssize_t const read_bytes = ::read(m_wake, &counter, sizeof counter);
    }
    if ((fds[0].revents & (POLLERR | POLLHUP)) != 0)
        return fail("the sound server closed the connection");
    if ((fds[0].revents & POLLIN) == 0)
        return true;
    std::uint8_t buffer[16384];
    for (;;) {
        ssize_t const got = ::recv(m_socket, buffer, sizeof buffer, 0);
        if (got > 0) {
            m_incoming.insert(m_incoming.end(), buffer, buffer + got);
            if (static_cast<std::size_t>(got) < sizeof buffer)
                return true;
            continue;
        }
        if (got == 0)
            return fail("the sound server closed the connection");
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return true;
        if (errno != EINTR)
            return fail("the sound server's socket failed: " + std::string(std::strerror(errno)));
    }
}

std::optional<std::vector<std::uint8_t>> Connection::reply_to(std::uint32_t serial, std::atomic<bool> const* stop, std::chrono::milliseconds longest)
{
    auto const until = std::chrono::steady_clock::now() + longest;
    while (!stop || !stop->load()) {
        if (!flush())
            return std::nullopt;
        while (std::optional<Packet> const packet = next()) {
            if (packet->header.channel != command_channel)
                continue;
            Reader reader(packet->payload);
            std::optional<std::uint32_t> const command = reader.u32();
            std::optional<std::uint32_t> const answered = reader.u32();
            if (!command || !answered || *answered != serial)
                continue;
            if (*command == static_cast<std::uint32_t>(Command::Error)) {
                fail("the sound server refused the stream (error " + std::to_string(reader.u32().value_or(0)) + ")");
                return std::nullopt;
            }
            if (*command == static_cast<std::uint32_t>(Command::Reply))
                return std::vector<std::uint8_t>(packet->payload.end() - static_cast<std::ptrdiff_t>(reader.remaining()), packet->payload.end());
        }
        auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
        if (left <= 0)
            break;
        if (!receive(static_cast<int>(std::min<long long>(left, 1000))))
            return std::nullopt;
    }
    fail("the sound server did not answer");
    return std::nullopt;
}

bool Connection::greet(std::string const& name, std::string const& role, std::atomic<bool> const* stop, std::chrono::milliseconds longest)
{
    std::uint32_t serial = next_serial();
    Writer auth(Command::Auth, serial);
    auth.u32(protocol_version).arbitrary(read_cookie());
    send(auth.packet());
    std::optional<std::vector<std::uint8_t>> const reply = reply_to(serial, stop, longest);
    if (!reply)
        return false;
    std::uint32_t const version = Reader(*reply).u32().value_or(0) & 0xFFFF;
    if (version < 22)
        return fail("the sound server speaks too old a protocol (" + std::to_string(version) + ")");

    std::vector<std::pair<std::string, std::string>> const properties {
        { "application.name", name },
        { "application.id", "com.sashfold.Sashfold" },
        { "application.process.binary", "sashfold" },
        { "media.role", role },
    };
    serial = next_serial();
    Writer client_name(Command::SetClientName, serial);
    client_name.proplist(properties);
    send(client_name.packet());
    return reply_to(serial, stop, longest).has_value();
}

}
