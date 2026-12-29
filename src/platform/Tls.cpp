#include "platform/Tls.h"

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// The one part of the TLS seam every OS shares: where the net layer leaves
// the HTTP fetch a validator may use for revocation lists.

namespace sashfold::platform {

namespace {

RevocationFetch& revocation_fetch_slot()
{
    static RevocationFetch fetch;
    return fetch;
}

}

TlsCarrier::TlsCarrier(TcpSocket socket)
    : m_socket(std::move(socket))
{
}

TlsCarrier::TlsCarrier(TlsSocket tunnel)
    : m_tunnel(std::make_unique<TlsSocket>(std::move(tunnel)))
{
}

TlsCarrier::TlsCarrier(TlsCarrier&&) noexcept = default;
TlsCarrier& TlsCarrier::operator=(TlsCarrier&&) noexcept = default;
TlsCarrier::~TlsCarrier() = default;

bool TlsCarrier::send_all(std::uint8_t const* data, std::size_t size)
{
    return m_tunnel ? m_tunnel->send_all(data, size) : m_socket && m_socket->send_all(data, size);
}

std::ptrdiff_t TlsCarrier::receive(std::uint8_t* buffer, std::size_t size)
{
    if (m_tunnel)
        return m_tunnel->receive(buffer, size);
    return m_socket ? m_socket->receive(buffer, size) : -1;
}

bool TlsCarrier::set_receive_timeout(int milliseconds)
{
    return m_tunnel ? m_tunnel->set_receive_timeout(milliseconds) : m_socket && m_socket->set_receive_timeout(milliseconds);
}

void TlsCarrier::shutdown()
{
    if (m_tunnel)
        m_tunnel->shutdown();
    else if (m_socket)
        m_socket->shutdown();
}

void TlsCarrier::close()
{
    if (m_tunnel)
        m_tunnel->close();
    else if (m_socket)
        m_socket->close();
}

std::optional<TlsSocket> TlsSocket::connect(TcpSocket socket, std::string const& host, std::uint16_t port, bool offer_h2,
    std::string* reason)
{
    return connect_over(TlsCarrier(std::move(socket)), host, port, offer_h2, reason);
}

void set_revocation_fetch(RevocationFetch fetch)
{
    revocation_fetch_slot() = std::move(fetch);
}

RevocationFetch const& revocation_fetch()
{
    return revocation_fetch_slot();
}

namespace {

std::mutex revocation_directory_mutex;
std::string revocation_directory_slot;

}

void set_revocation_directory(std::string directory)
{
    std::lock_guard<std::mutex> const lock(revocation_directory_mutex);
    revocation_directory_slot = std::move(directory);
}

std::string revocation_directory()
{
    std::lock_guard<std::mutex> const lock(revocation_directory_mutex);
    return revocation_directory_slot;
}

namespace {

std::mutex exceptions_mutex;
std::vector<std::pair<std::string, std::string>> exceptions_slot; // host, SHA-256 hex

std::string lower(std::string_view text)
{
    std::string out(text);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

}

void add_certificate_exception(std::string const& host, std::string const& sha256_hex)
{
    std::lock_guard<std::mutex> const lock(exceptions_mutex);
    std::pair<std::string, std::string> entry { lower(host), lower(sha256_hex) };
    if (std::find(exceptions_slot.begin(), exceptions_slot.end(), entry) == exceptions_slot.end())
        exceptions_slot.push_back(std::move(entry));
}

bool has_certificate_exception(std::string_view host, std::string_view sha256_hex)
{
    std::lock_guard<std::mutex> const lock(exceptions_mutex);
    std::pair<std::string, std::string> const wanted { lower(host), lower(sha256_hex) };
    return std::find(exceptions_slot.begin(), exceptions_slot.end(), wanted) != exceptions_slot.end();
}

bool host_has_certificate_exception(std::string_view host)
{
    std::lock_guard<std::mutex> const lock(exceptions_mutex);
    std::string const wanted = lower(host);
    return std::any_of(exceptions_slot.begin(), exceptions_slot.end(), [&](auto const& entry) { return entry.first == wanted; });
}

bool remove_certificate_exceptions(std::string_view host)
{
    std::lock_guard<std::mutex> const lock(exceptions_mutex);
    std::string const wanted = lower(host);
    return std::erase_if(exceptions_slot, [&](auto const& entry) { return entry.first == wanted; }) > 0;
}

namespace {

std::mutex facts_mutex;
std::map<std::string, TlsFacts> facts_slot; // by "host:port"

std::string facts_key(std::string_view host, std::uint16_t port)
{
    return lower(host) + ":" + std::to_string(port);
}

}

void note_tls_facts(std::string_view host, std::uint16_t port, TlsFacts facts)
{
    std::lock_guard<std::mutex> const lock(facts_mutex);
    // No more servers than a long run of the browser meets.
    if (facts_slot.size() > 4096)
        facts_slot.clear();
    TlsFacts& kept = facts_slot[facts_key(host, port)];
    if (facts.chain.empty()) {
        // A resumed session: the certificates are those of the session resumed.
        facts.chain = std::move(kept.chain);
        facts.excepted = kept.excepted;
    }
    kept = std::move(facts);
}

std::optional<TlsFacts> tls_facts(std::string_view host, std::uint16_t port)
{
    std::lock_guard<std::mutex> const lock(facts_mutex);
    auto const found = facts_slot.find(facts_key(host, port));
    if (found == facts_slot.end())
        return std::nullopt;
    return found->second;
}

}
