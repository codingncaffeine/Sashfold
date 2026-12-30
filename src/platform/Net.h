#pragma once

// The platform networking seam: TCP + name resolution through the
// OS interface — Winsock on Windows, BSD sockets elsewhere. Synchronous for
// the fetch pipeline; the event-loop integration comes later.
// The loopback listener exists for hermetic tests.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::platform {

// What a connect cost, in milliseconds: the name lookup and the TCP
// handshake, for the instruments that ask where a page's time went.
struct ConnectTiming {
    double resolve_ms = 0;
    double connect_ms = 0;
};

// What the system's resolver says of a name: its addresses as numbers, each
// once, in the resolver's order, and the name they are really kept under.
// Asked afresh each time; nothing when the name has none.
struct HostAddresses {
    std::string canonical_name;
    std::vector<std::string> addresses;
};
std::optional<HostAddresses> addresses_of(std::string const& host);

class TcpSocket {
public:
    // Connects to a DNS name or address literal (getaddrinfo — an OS
    // interface — does the resolving). `timing`, when given, receives what
    // the lookup and the connect took, on failure too.
    static std::optional<TcpSocket> connect(std::string const& host, std::uint16_t port,
        ConnectTiming* timing = nullptr);
    // Looks the name up into the process's host cache (platform/HostCache.h),
    // where the connect that follows (a page's dns-prefetch hint) finds it.
    // False when the name has no address.
    static bool look_up(std::string const& host);

    TcpSocket(TcpSocket&& other) noexcept;
    TcpSocket& operator=(TcpSocket&& other) noexcept;
    TcpSocket(TcpSocket const&) = delete;
    TcpSocket& operator=(TcpSocket const&) = delete;
    ~TcpSocket();

    bool send_all(std::uint8_t const* data, std::size_t size);
    // >0 bytes received, 0 orderly close, <0 error.
    std::ptrdiff_t receive(std::uint8_t* buffer, std::size_t size);
    // How long one receive may wait for the peer before it fails; zero
    // (the default) waits for as long as the peer takes.
    bool set_receive_timeout(int milliseconds);
    // The address of the other end, as numbers ("192.0.2.1", "2001:db8::1");
    // empty when it cannot be told.
    std::string peer_address() const;
    // Ends both directions without giving up the handle: a receive blocked
    // on another thread returns at once, which close() alone does not
    // promise. Safe to call from any thread while the socket is in use.
    void shutdown();
    void close();

private:
    friend class TcpListener;
    explicit TcpSocket(std::uintptr_t handle)
        : m_handle(handle)
    {
    }
    std::uintptr_t m_handle;
};

class TcpListener {
public:
    // Binds 127.0.0.1 on the given port (0 = ephemeral).
    static std::optional<TcpListener> listen_loopback(std::uint16_t port = 0);

    TcpListener(TcpListener&& other) noexcept;
    TcpListener& operator=(TcpListener&& other) noexcept;
    TcpListener(TcpListener const&) = delete;
    TcpListener& operator=(TcpListener const&) = delete;
    ~TcpListener();

    std::uint16_t port() const { return m_port; }
    std::optional<TcpSocket> accept();
    void close();

private:
    TcpListener(std::uintptr_t handle, std::uint16_t port)
        : m_handle(handle)
        , m_port(port)
    {
    }
    std::uintptr_t m_handle;
    std::uint16_t m_port;
};

}
