#include "net/Connections.h"

#include "net/Http2Session.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace sashfold::net {

std::optional<Connection> Connection::open(std::string const& host, std::uint16_t port,
    bool secure, std::string& error, ConnectionTiming* timing, bool offer_h2)
{
    // (IPv6 hosts are stored bracket-free, which is what getaddrinfo wants;
    // the messages put the brackets back for the reader.)
    std::string const shown = host.find(':') != std::string::npos ? "[" + host + "]" : host;
    platform::ConnectTiming connected;
    auto tcp = platform::TcpSocket::connect(host, port, &connected);
    if (timing) {
        timing->resolve_ms = connected.resolve_ms;
        timing->connect_ms = connected.connect_ms;
    }
    if (!tcp) {
        error = "could not connect to " + shown;
        return std::nullopt;
    }
    Connection connection;
    connection.m_peer = tcp->peer_address();
    if (secure) {
        auto const handshake_started = std::chrono::steady_clock::now();
        std::string reason;
        auto tls = platform::TlsSocket::connect(std::move(*tcp), host, port, offer_h2, &reason);
        if (timing)
            timing->tls_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - handshake_started).count();
        if (!tls) {
            error = "TLS handshake or certificate validation failed for " + shown + (reason.empty() ? "" : ": " + reason);
            return std::nullopt;
        }
        connection.m_tls = std::move(*tls);
    } else {
        connection.m_tcp = std::move(*tcp);
    }
    return connection;
}

namespace {

// What became of asking a proxy for a tunnel.
struct TunnelAnswer {
    std::string error; // empty: the tunnel is up
    bool sign_in = false; // the proxy wants signing in to
    AuthChallengeWords challenge;
};

std::string shown_host(std::string const& host)
{
    return host.find(':') != std::string::npos ? "[" + host + "]" : host;
}

std::string shown_proxy(ProxyServer const& proxy)
{
    return shown_host(proxy.host) + ":" + std::to_string(proxy.port);
}

template <typename Stream>
bool send_text(Stream& stream, std::string const& text)
{
    return stream.send_all(reinterpret_cast<std::uint8_t const*>(text.data()), text.size());
}

template <typename Stream>
bool receive_exactly(Stream& stream, std::uint8_t* into, std::size_t size)
{
    std::size_t got = 0;
    while (got < size) {
        std::ptrdiff_t const more = stream.receive(into + got, size - got);
        if (more <= 0)
            return false;
        got += static_cast<std::size_t>(more);
    }
    return true;
}

std::string lowered_field(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// CONNECT (RFC 9110, 9.3.6): the proxy is asked for a tunnel to the host,
// and says 2xx when what follows is the host's own bytes. Its answer is
// read a byte at a time: the byte after it is already the server's.
template <typename Stream>
TunnelAnswer connect_tunnel(Stream& stream, ProxyServer const& proxy, std::string const& host, std::uint16_t port,
    std::optional<ProxyCredentials> const& credentials)
{
    TunnelAnswer answer;
    std::string const target = shown_host(host) + ":" + std::to_string(port);
    std::string request = "CONNECT " + target + " HTTP/1.1\r\nHost: " + target + "\r\n";
    if (credentials)
        request += "Proxy-Authorization: " + basic_authorization(*credentials) + "\r\n";
    request += "Proxy-Connection: keep-alive\r\n\r\n";
    if (!send_text(stream, request)) {
        answer.error = "the proxy at " + shown_proxy(proxy) + " closed the connection";
        return answer;
    }
    std::string head;
    while (!head.ends_with("\r\n\r\n")) {
        std::uint8_t byte = 0;
        if (head.size() > 64 * 1024 || stream.receive(&byte, 1) <= 0) {
            answer.error = "the proxy at " + shown_proxy(proxy) + " gave no answer";
            return answer;
        }
        head.push_back(static_cast<char>(byte));
    }
    // "HTTP/1.1 200 Connection established"
    std::size_t const line_end = head.find("\r\n");
    std::string const line = head.substr(0, line_end);
    int status = 0;
    if (line.starts_with("HTTP/1.") && line.size() >= 12 && line[8] == ' ') {
        for (std::size_t i = 9; i < 12; ++i)
            status = line[i] >= '0' && line[i] <= '9' ? status * 10 + (line[i] - '0') : 1000;
    }
    if (status >= 200 && status < 300)
        return answer;
    if (status == 407) {
        answer.sign_in = true;
        // The first way of signing in it names that is known here.
        std::size_t at = line_end + 2;
        while (at < head.size()) {
            std::size_t const end = head.find("\r\n", at);
            std::string const field = head.substr(at, end - at);
            at = end + 2;
            std::size_t const colon = field.find(':');
            if (colon == std::string::npos || lowered_field(field.substr(0, colon)) != "proxy-authenticate")
                continue;
            AuthChallengeWords const words = parse_auth_challenge(std::string_view(field).substr(colon + 1));
            if (answer.challenge.scheme.empty() || (words.scheme == "basic" && answer.challenge.scheme != "basic"))
                answer.challenge = words;
        }
        answer.error = "the proxy at " + shown_proxy(proxy) + " needs signing in to";
        return answer;
    }
    answer.error = "the proxy at " + shown_proxy(proxy) + " refused the connection to " + shown_host(host)
        + (status >= 100 && status < 1000 ? " (" + line.substr(9) + ")" : std::string());
    return answer;
}

// SOCKS 5 (RFC 1928), signing in by name and password where asked (RFC
// 1929). The host goes as a name: the proxy looks it up.
template <typename Stream>
std::string socks5_tunnel(Stream& stream, ProxyServer const& proxy, std::string const& host, std::uint16_t port,
    std::optional<ProxyCredentials> const& credentials)
{
    std::string const who = "the SOCKS proxy at " + shown_proxy(proxy);
    std::vector<std::uint8_t> hello { 0x05, static_cast<std::uint8_t>(credentials ? 2 : 1), 0x00 };
    if (credentials)
        hello.push_back(0x02);
    std::uint8_t chosen[2];
    if (!stream.send_all(hello.data(), hello.size()) || !receive_exactly(stream, chosen, 2) || chosen[0] != 0x05)
        return who + " gave no answer";
    if (chosen[1] == 0x02 && credentials) {
        if (credentials->username.size() > 255 || credentials->password.size() > 255)
            return who + " cannot be signed in to with a name or password that long";
        std::vector<std::uint8_t> sign_in { 0x01, static_cast<std::uint8_t>(credentials->username.size()) };
        sign_in.insert(sign_in.end(), credentials->username.begin(), credentials->username.end());
        sign_in.push_back(static_cast<std::uint8_t>(credentials->password.size()));
        sign_in.insert(sign_in.end(), credentials->password.begin(), credentials->password.end());
        std::uint8_t said[2];
        if (!stream.send_all(sign_in.data(), sign_in.size()) || !receive_exactly(stream, said, 2))
            return who + " gave no answer";
        if (said[1] != 0x00)
            return who + " refused the name and password";
    } else if (chosen[1] != 0x00) {
        return who + " needs signing in to";
    }
    if (host.size() > 255)
        return who + " cannot be asked for a host with a name that long";
    std::vector<std::uint8_t> ask { 0x05, 0x01, 0x00, 0x03, static_cast<std::uint8_t>(host.size()) };
    ask.insert(ask.end(), host.begin(), host.end());
    ask.push_back(static_cast<std::uint8_t>(port >> 8));
    ask.push_back(static_cast<std::uint8_t>(port & 0xff));
    std::uint8_t reply[4];
    if (!stream.send_all(ask.data(), ask.size()) || !receive_exactly(stream, reply, 4) || reply[0] != 0x05)
        return who + " gave no answer";
    if (reply[1] != 0x00) {
        static constexpr char const* why[] = { "", "failed", "does not allow the connection", "cannot reach the network", "cannot reach the host",
            "was refused by the host", "waited too long", "does not know the command", "does not know that kind of address" };
        return who + " " + (reply[1] < 9 ? why[reply[1]] : "failed") + " (to " + shown_host(host) + ")";
    }
    // The address it bound, which nothing here needs: read past it.
    std::uint8_t rest[258];
    std::size_t length = 0;
    if (reply[3] == 0x01) {
        length = 4;
    } else if (reply[3] == 0x04) {
        length = 16;
    } else if (reply[3] == 0x03) {
        std::uint8_t size = 0;
        if (!receive_exactly(stream, &size, 1))
            return who + " gave no answer";
        length = size;
    } else {
        return who + " answered with an address of no known kind";
    }
    if (!receive_exactly(stream, rest, length + 2))
        return who + " gave no answer";
    return {};
}

// SOCKS 4, and 4a for a host that is a name (the proxy looks it up).
template <typename Stream>
std::string socks4_tunnel(Stream& stream, ProxyServer const& proxy, std::string const& host, std::uint16_t port)
{
    std::string const who = "the SOCKS proxy at " + shown_proxy(proxy);
    std::vector<std::uint8_t> ask { 0x04, 0x01, static_cast<std::uint8_t>(port >> 8), static_cast<std::uint8_t>(port & 0xff) };
    // An IPv4 address as it is; anything else as 0.0.0.1 with the name after.
    std::uint8_t address[4] = { 0, 0, 0, 1 };
    bool literal = false;
    {
        unsigned parts[4] = {};
        int count = 0;
        bool digits = !host.empty();
        unsigned value = 0;
        bool any = false;
        for (std::size_t i = 0; i <= host.size() && digits; ++i) {
            if (i == host.size() || host[i] == '.') {
                digits = any && value <= 255 && count < 4;
                if (digits)
                    parts[count++] = value;
                value = 0;
                any = false;
            } else if (host[i] >= '0' && host[i] <= '9') {
                value = value * 10 + static_cast<unsigned>(host[i] - '0');
                any = true;
                digits = value <= 255;
            } else {
                digits = false;
            }
        }
        if (digits && count == 4) {
            literal = true;
            for (int i = 0; i < 4; ++i)
                address[i] = static_cast<std::uint8_t>(parts[i]);
        }
    }
    ask.insert(ask.end(), address, address + 4);
    ask.insert(ask.end(), proxy.username.begin(), proxy.username.end());
    ask.push_back(0x00);
    if (!literal) {
        ask.insert(ask.end(), host.begin(), host.end());
        ask.push_back(0x00);
    }
    std::uint8_t reply[8];
    if (!stream.send_all(ask.data(), ask.size()) || !receive_exactly(stream, reply, 8))
        return who + " gave no answer";
    if (reply[1] != 0x5a)
        return who + " refused the connection to " + shown_host(host);
    return {};
}

}

std::string Connection::proxy_authorization() const
{
    if (!m_forwards)
        return {};
    std::optional<ProxyCredentials> const credentials = proxy_credentials(m_proxy);
    return credentials ? basic_authorization(*credentials) : std::string();
}

std::optional<Connection> Connection::open_through(ProxyServer const& proxy, std::string const& host, std::uint16_t port,
    bool secure, std::string& error, ConnectionTiming* timing, bool offer_h2, bool tunnel)
{
    if (proxy.direct())
        return open(host, port, secure, error, timing, offer_h2);
    bool const web_proxy = proxy.kind == ProxyServer::Kind::Http || proxy.kind == ProxyServer::Kind::Https;
    bool const tunneled = !web_proxy || secure || tunnel;
    // A proxy that wants signing in to is asked again, signed in, on a new
    // connection: once with what is known, once more with what was answered
    // when that was refused.
    std::optional<ProxyCredentials> credentials = proxy_credentials(proxy);
    for (int attempt = 0; attempt < 3; ++attempt) {
        platform::ConnectTiming connected;
        auto tcp = platform::TcpSocket::connect(proxy.host, proxy.port, &connected);
        if (timing) {
            timing->resolve_ms += connected.resolve_ms;
            timing->connect_ms += connected.connect_ms;
        }
        if (!tcp) {
            error = "could not connect to the proxy at " + shown_proxy(proxy);
            return std::nullopt;
        }
        Connection connection;
        connection.m_proxy = proxy;
        connection.m_peer = tcp->peer_address();
        TunnelAnswer answer;
        auto const handshake_started = std::chrono::steady_clock::now();
        auto const note_tls = [&] {
            if (timing)
                timing->tls_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - handshake_started).count();
        };
        // TLS with the host, over a tunnel that is up.
        auto const to_host = [&](platform::TlsCarrier carrier) {
            std::string reason;
            auto tls = platform::TlsSocket::connect_over(std::move(carrier), host, port, offer_h2, &reason);
            note_tls();
            if (!tls) {
                error = "TLS handshake or certificate validation failed for " + shown_host(host) + (reason.empty() ? "" : ": " + reason);
                return false;
            }
            connection.m_tls = std::move(*tls);
            return true;
        };
        if (proxy.kind == ProxyServer::Kind::Socks5 || proxy.kind == ProxyServer::Kind::Socks4) {
            error = proxy.kind == ProxyServer::Kind::Socks5 ? socks5_tunnel(*tcp, proxy, host, port, credentials)
                                                            : socks4_tunnel(*tcp, proxy, host, port);
            if (!error.empty())
                return std::nullopt;
            if (secure) {
                if (!to_host(platform::TlsCarrier(std::move(*tcp))))
                    return std::nullopt;
            } else {
                connection.m_tcp = std::move(*tcp);
            }
            return connection;
        }
        if (proxy.kind == ProxyServer::Kind::Http) {
            if (!tunneled) {
                connection.m_tcp = std::move(*tcp);
                connection.m_forwards = true;
                return connection;
            }
            answer = connect_tunnel(*tcp, proxy, host, port, credentials);
            if (answer.error.empty()) {
                if (secure) {
                    if (!to_host(platform::TlsCarrier(std::move(*tcp))))
                        return std::nullopt;
                } else {
                    connection.m_tcp = std::move(*tcp);
                }
                return connection;
            }
        } else {
            // The proxy itself is spoken to over TLS.
            std::string reason;
            auto to_proxy = platform::TlsSocket::connect(std::move(*tcp), proxy.host, proxy.port, false, &reason);
            if (!to_proxy) {
                note_tls();
                error = "TLS handshake or certificate validation failed for the proxy at " + shown_proxy(proxy)
                    + (reason.empty() ? "" : ": " + reason);
                return std::nullopt;
            }
            if (!tunneled) {
                note_tls();
                connection.m_tls = std::move(*to_proxy);
                connection.m_forwards = true;
                return connection;
            }
            answer = connect_tunnel(*to_proxy, proxy, host, port, credentials);
            if (answer.error.empty()) {
                if (secure) {
                    if (!to_host(platform::TlsCarrier(std::move(*to_proxy))))
                        return std::nullopt;
                } else {
                    note_tls();
                    connection.m_tls = std::move(*to_proxy);
                }
                return connection;
            }
        }
        error = answer.error;
        if (!answer.sign_in)
            return std::nullopt;
        ProxyChallenge challenge;
        challenge.proxy = proxy;
        challenge.scheme = answer.challenge.scheme;
        challenge.realm = answer.challenge.realm;
        challenge.url = std::string(secure ? "https://" : "http://") + shown_host(host) + ":" + std::to_string(port) + "/";
        challenge.failed_before = credentials.has_value();
        credentials = proxy_credentials(proxy, &challenge);
        if (!credentials)
            return std::nullopt;
    }
    return std::nullopt;
}

std::optional<Connection> Connection::open_by_route(std::vector<ProxyServer> const& route, std::string const& host, std::uint16_t port,
    bool secure, std::string& error, ConnectionTiming* timing, bool offer_h2, bool tunnel)
{
    if (route.empty())
        return open(host, port, secure, error, timing, offer_h2);
    for (std::size_t i = 0; i < route.size(); ++i) {
        std::string why;
        std::optional<Connection> connection = open_through(route[i], host, port, secure, why, timing, offer_h2, tunnel);
        if (connection) {
            note_proxy_worked(route[i]);
            return connection;
        }
        error = why;
        if (route[i].direct())
            continue;
        // A proxy that answered, and said no, is not down: only one that
        // could not be reached or spoken to is passed over from now on.
        bool const unreachable = why.starts_with("could not connect to the proxy") || why.find("gave no answer") != std::string::npos
            || why.find("closed the connection") != std::string::npos || why.find("failed for the proxy") != std::string::npos;
        if (unreachable)
            note_proxy_failed(route[i]);
        report_proxy_error(route[i], why);
        if (!unreachable)
            return std::nullopt;
    }
    return std::nullopt;
}

bool Connection::send_all(std::uint8_t const* data, std::size_t size)
{
    if (m_tls)
        return m_tls->send_all(data, size);
    if (m_tcp)
        return m_tcp->send_all(data, size);
    return false;
}

std::ptrdiff_t Connection::receive(std::uint8_t* buffer, std::size_t size)
{
    if (m_tls)
        return m_tls->receive(buffer, size);
    if (m_tcp)
        return m_tcp->receive(buffer, size);
    return -1;
}

bool Connection::set_receive_timeout(int milliseconds)
{
    if (m_tls)
        return m_tls->set_receive_timeout(milliseconds);
    if (m_tcp)
        return m_tcp->set_receive_timeout(milliseconds);
    return false;
}

void Connection::shutdown()
{
    if (m_tls)
        m_tls->shutdown();
    if (m_tcp)
        m_tcp->shutdown();
}

std::string origin_key(bool secure, std::string const& host, std::uint16_t port)
{
    return (secure ? "https://" : "http://") + host + ":" + std::to_string(port);
}

std::string origin_key(bool secure, std::string const& host, std::uint16_t port, ProxyServer const& proxy)
{
    std::string key = origin_key(secure, host, port);
    if (!proxy.direct())
        key += " via " + proxy.key();
    return key;
}

void ConnectionPool::expire(std::int64_t now)
{
    std::erase_if(m_idle, [&](Idle const& idle) { return now - idle.since > m_max_idle_seconds; });
}

std::optional<Connection> ConnectionPool::take(std::string const& key, std::int64_t now)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    expire(now);
    auto const found = std::find_if(m_idle.rbegin(), m_idle.rend(),
        [&](Idle const& idle) { return idle.key == key; });
    if (found == m_idle.rend())
        return std::nullopt;
    Connection connection = std::move(found->connection);
    m_idle.erase(std::next(found).base());
    ++m_stats.reused;
    return connection;
}

void ConnectionPool::give(std::string const& key, Connection connection, std::int64_t now)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    expire(now);
    if (m_max_idle == 0 || m_max_idle_per_origin == 0)
        return;
    auto const same_origin = [&](Idle const& idle) { return idle.key == key; };
    if (static_cast<std::size_t>(std::count_if(m_idle.begin(), m_idle.end(), same_origin))
        >= m_max_idle_per_origin) {
        m_idle.erase(std::find_if(m_idle.begin(), m_idle.end(), same_origin));
    }
    if (m_idle.size() >= m_max_idle)
        m_idle.erase(m_idle.begin());
    m_idle.push_back(Idle { key, std::move(connection), now });
}

ConnectionPool::~ConnectionPool()
{
    std::map<std::string, std::shared_ptr<Http2Session>> sessions;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        sessions.swap(m_sessions);
    }
    for (auto& [key, session] : sessions)
        session->close();
}

void ConnectionPool::clear()
{
    std::map<std::string, std::shared_ptr<Http2Session>> sessions;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_idle.clear();
        sessions.swap(m_sessions);
    }
    for (auto& [key, session] : sessions)
        session->close();
}

void ConnectionPool::expire_sessions(std::int64_t now, std::vector<std::shared_ptr<Http2Session>>& gone)
{
    for (auto it = m_sessions.begin(); it != m_sessions.end();) {
        if (!it->second->accepting() || it->second->idle_seconds(now) > m_max_idle_seconds) {
            gone.push_back(std::move(it->second));
            it = m_sessions.erase(it);
        } else {
            ++it;
        }
    }
}

std::shared_ptr<Http2Session> ConnectionPool::find_session(std::string const& key, std::int64_t now, bool& claimed,
    std::string& failure)
{
    claimed = false;
    failure.clear();
    std::vector<std::shared_ptr<Http2Session>> gone;
    std::shared_ptr<Http2Session> found;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        std::optional<std::uint64_t> failures_seen;
        while (true) {
            expire_sessions(now, gone);
            if (m_http1_only.contains(key))
                break;
            auto const session = m_sessions.find(key);
            if (session != m_sessions.end()) {
                found = session->second;
                ++m_stats.reused;
                break;
            }
            Connecting& connecting = m_connecting[key];
            bool const waited_in_vain = failures_seen && connecting.failures != *failures_seen;
            // The connection waited on could not be opened: this fetch's
            // own would meet the same end, so it takes that one's error.
            if (waited_in_vain && !connecting.failure.empty()) {
                failure = connecting.failure;
                break;
            }
            // Nobody opening one, or the one waited on came to nothing for
            // another reason: this fetch opens its own, beside any other
            // that waited with it.
            if (connecting.claimants == 0 || waited_in_vain) {
                ++connecting.claimants;
                claimed = true;
                break;
            }
            if (!failures_seen)
                failures_seen = connecting.failures;
            ++connecting.waiters;
            m_settled.wait(lock);
            --m_connecting[key].waiters;
        }
        auto const entry = m_connecting.find(key);
        if (entry != m_connecting.end() && entry->second.claimants == 0 && entry->second.waiters == 0)
            m_connecting.erase(entry);
    }
    // An idle session goes now, with a GOAWAY. One the server sent away may
    // still be finishing streams for the fetches that hold it; it ends on
    // its own when they are done, and the last of them releases it.
    for (std::shared_ptr<Http2Session> const& session : gone) {
        if (session->accepting())
            session->close();
    }
    return found;
}

void ConnectionPool::settle(std::string const& key, std::shared_ptr<Http2Session> session, std::string failure)
{
    std::shared_ptr<Http2Session> replaced;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        auto const entry = m_connecting.find(key);
        if (entry != m_connecting.end()) {
            Connecting& connecting = entry->second;
            if (connecting.claimants > 0)
                --connecting.claimants;
            if (!session) {
                ++connecting.failures;
                connecting.failure = std::move(failure);
            }
            if (connecting.claimants == 0 && connecting.waiters == 0)
                m_connecting.erase(entry);
        }
        if (session) {
            ++m_stats.sessions;
            std::shared_ptr<Http2Session>& slot = m_sessions[key];
            replaced = std::move(slot);
            slot = std::move(session);
        }
    }
    m_settled.notify_all();
}

void ConnectionPool::note_http1_only(std::string const& key)
{
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        // Bounded, as the origins a session meets are not: past the bound
        // the memory starts over, and an origin forgotten costs one more
        // connection that asks for h2 and is told otherwise.
        if (m_http1_only.size() >= 4096)
            m_http1_only.clear();
        m_http1_only.insert(key);
    }
    m_settled.notify_all();
}

bool ConnectionPool::http1_only(std::string const& key) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_http1_only.contains(key);
}

std::size_t ConnectionPool::sessions() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_sessions.size();
}

}
