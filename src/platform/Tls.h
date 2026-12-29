#pragma once

// The TLS seam: on Windows and macOS the OS interface carries TLS (SChannel
// / Network.framework — shipped with, patched by, and trusted like the OS);
// on Linux the client is ours (net/tls), over the OS's own trust store.
// Certificate validation happens inside the platform implementation; a
// failed handshake is indistinguishable from a refused connection on
// purpose — the caller shows the cert-error page policy when the shell
// lands.

#include "platform/Net.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::platform {

class TlsCarrier;

class TlsSocket {
public:
    // True when this build carries a TLS backend.
    static bool available();

    // Takes ownership of the connected socket and runs the handshake with
    // SNI for `host`. nullopt on any handshake or validation failure. The
    // port names, with the host, the server whose session the connection
    // may resume and whose tickets it keeps for the next one. With
    // `offer_h2`, the hello offers ALPN "h2" ahead of "http/1.1"; alpn()
    // then says which the server chose. A backend without ALPN offers
    // neither and reports nothing chosen, which reads as HTTP/1.1.
    // `reason`, when given, is told why a handshake failed — what the
    // certificate check or the protocol refused — where the backend knows.
    static std::optional<TlsSocket> connect(TcpSocket socket, std::string const& host, std::uint16_t port = 443,
        bool offer_h2 = false, std::string* reason = nullptr);
    // The same over whatever carries it: a socket, or another TLS
    // connection (to a server behind a proxy that is itself spoken to over
    // TLS, whose connection becomes a tunnel to the server).
    static std::optional<TlsSocket> connect_over(TlsCarrier carrier, std::string const& host, std::uint16_t port = 443,
        bool offer_h2 = false, std::string* reason = nullptr);

    TlsSocket(TlsSocket&&) noexcept;
    TlsSocket& operator=(TlsSocket&&) noexcept;
    TlsSocket(TlsSocket const&) = delete;
    TlsSocket& operator=(TlsSocket const&) = delete;
    ~TlsSocket();

    // One thread may receive while another sends: an HTTP/2 connection is
    // read by its own thread and written by the fetches it carries. Two
    // senders, or two receivers, must take turns.
    bool send_all(std::uint8_t const* data, std::size_t size);
    // >0 plaintext bytes, 0 orderly close, <0 error.
    std::ptrdiff_t receive(std::uint8_t* buffer, std::size_t size);
    // As TcpSocket::set_receive_timeout, on the socket underneath.
    bool set_receive_timeout(int milliseconds);
    // The application protocol the server chose, or empty.
    std::string alpn() const;
    // As TcpSocket::shutdown: wakes a receive blocked on another thread.
    void shutdown();
    void close();

private:
    struct Impl;
    explicit TlsSocket(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
};

// What a TLS connection is carried over: a TCP socket, or a TLS connection
// that tunnels to the server. It owns what it carries.
class TlsCarrier {
public:
    TlsCarrier(TcpSocket socket);
    TlsCarrier(TlsSocket tunnel);
    TlsCarrier(TlsCarrier&&) noexcept;
    TlsCarrier& operator=(TlsCarrier&&) noexcept;
    ~TlsCarrier();

    bool send_all(std::uint8_t const* data, std::size_t size);
    std::ptrdiff_t receive(std::uint8_t* buffer, std::size_t size);
    bool set_receive_timeout(int milliseconds);
    void shutdown();
    void close();

private:
    std::optional<TcpSocket> m_socket;
    std::unique_ptr<TlsSocket> m_tunnel;
};

// Revocation lists travel over plain HTTP, and the platform layer has no
// HTTP client of its own: the net layer installs one here, and the TLS
// backend that validates chains itself (Linux) asks it for a CRL by URL.
// The fetch returns the list's bytes, or nothing when the point could not
// be reached — which the validator treats as a soft pass, as the OS
// validators do. With nothing installed, revocation is not consulted.
using RevocationFetch = std::function<std::vector<std::uint8_t>(std::string const& url)>;
void set_revocation_fetch(RevocationFetch fetch);
RevocationFetch const& revocation_fetch();

// Where a backend that keeps revocation lists itself (Linux) writes them so
// the next run reads them instead of downloading them again; empty keeps
// them in memory. Windows' validator keeps its own (CryptnetUrlCache).
void set_revocation_directory(std::string directory);
std::string revocation_directory();

// The certificates the reader chose to go on to anyway, from the warning
// page, for this run of the browser (as Chrome keeps them): a host with
// the SHA-256 of the certificate it showed, lower-case hex. A backend that
// validates chains itself accepts that certificate from that host, and no
// other, unless it is revoked. Safe from any thread.
void add_certificate_exception(std::string const& host, std::string const& sha256_hex);
bool has_certificate_exception(std::string_view host, std::string_view sha256_hex);
// Whether the reader made any exception for the host: the address field
// says Not secure for it.
bool host_has_certificate_exception(std::string_view host);
// The exceptions for a host are taken back; whether there were any. A
// connection made before stays open until it is closed.
bool remove_certificate_exceptions(std::string_view host);

// What the latest handshake with a server settled, kept for whoever shows
// the reader what is known of a site: the protocol's version and the cipher
// suite by their names, the application protocol chosen, and the server's
// certificates as it sent them, DER, its own first. A connection that
// resumed an earlier session sent no certificates: the ones of the session
// it resumed stand. Safe from any thread.
struct TlsFacts {
    std::string protocol; // "TLS 1.3"
    std::string cipher_suite; // "TLS_AES_128_GCM_SHA256"
    std::string application_protocol; // "h2", "http/1.1", or empty
    std::vector<std::vector<std::uint8_t>> chain;
    // The chain did not check out, and was let through by an exception
    // the reader made.
    bool excepted = false;
};
void note_tls_facts(std::string_view host, std::uint16_t port, TlsFacts facts);
std::optional<TlsFacts> tls_facts(std::string_view host, std::uint16_t port = 443);

}
