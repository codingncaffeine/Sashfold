#include "net/WebSocket.h"

#include "core/Base64.h"
#include "crypto/Sha1.h"
#include "net/Connections.h"
#include "net/HttpAuth.h"
#include "net/Http.h"
#include "net/WebSocketFrames.h"
#include "platform/Random.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace sashfold::net {

namespace {

// RFC 6455 §4.2.2: what the server's Sec-WebSocket-Accept is made from.
constexpr std::string_view accept_guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

std::string lower(std::string_view text)
{
    std::string out(text);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

std::string_view trim(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    return text;
}

// One frame, masked as a client's are (RFC 6455 §5.2): the opcode byte, the
// length in 1, 3 or 9 bytes, the four mask bytes, then the payload under the
// mask. Sized once and written in place.
std::vector<std::uint8_t> masked_frame(std::uint8_t opcode, std::span<std::uint8_t const> payload)
{
    std::size_t const length_bytes = payload.size() < 126 ? 1 : payload.size() <= 0xFFFF ? 3 : 9;
    std::vector<std::uint8_t> frame(1 + length_bytes + 4 + payload.size());
    std::size_t at = 0;
    frame[at++] = static_cast<std::uint8_t>(0x80 | opcode);
    if (length_bytes == 1) {
        frame[at++] = static_cast<std::uint8_t>(0x80 | payload.size());
    } else if (length_bytes == 3) {
        frame[at++] = 0x80 | 126;
        frame[at++] = static_cast<std::uint8_t>(payload.size() >> 8);
        frame[at++] = static_cast<std::uint8_t>(payload.size());
    } else {
        frame[at++] = 0x80 | 127;
        for (int shift = 56; shift >= 0; shift -= 8)
            frame[at++] = static_cast<std::uint8_t>(static_cast<std::uint64_t>(payload.size()) >> shift);
    }
    std::uint8_t mask[4];
    platform::fill_random(mask);
    for (std::uint8_t const byte : mask)
        frame[at++] = byte;
    for (std::size_t i = 0; i < payload.size(); ++i)
        frame[at++] = static_cast<std::uint8_t>(payload[i] ^ mask[i % 4]);
    return frame;
}

// A close frame's body: the code, when there is one, and the reason.
std::vector<std::uint8_t> close_body(std::optional<int> code, std::string const& reason)
{
    std::vector<std::uint8_t> body;
    if (code) {
        body.push_back(static_cast<std::uint8_t>(*code >> 8));
        body.push_back(static_cast<std::uint8_t>(*code));
        body.insert(body.end(), reason.begin(), reason.end());
    }
    return body;
}

}

std::shared_ptr<WebSocket> WebSocket::start(Request request, Events events)
{
    std::shared_ptr<WebSocket> socket(new WebSocket(std::move(request), std::move(events)));
    std::shared_ptr<WebSocket> held = socket;
    socket->m_thread = std::thread([held] { held->run(); });
    return socket;
}

WebSocket::WebSocket(Request request, Events events)
    : m_request(std::move(request))
    , m_events(std::move(events))
{
}

WebSocket::WebSocket() = default;

WebSocket::~WebSocket()
{
    // The reader holds the last reference while it runs, so the object ends
    // on that thread as it returns, or on the owner's once it has.
    if (m_thread.joinable()) {
        if (m_thread.get_id() == std::this_thread::get_id())
            m_thread.detach();
        else
            m_thread.join();
    }
}

void WebSocket::run()
{
    if (m_events.ahead) {
        if (std::optional<std::string> const refused = m_events.ahead(m_request)) {
            if (!m_aborted && m_events.failed)
                m_events.failed(*refused);
            finish(1006, std::string(), false);
            return;
        }
    }
    std::vector<std::uint8_t> leftover;
    std::string protocol;
    std::string why;
    std::optional<SignInTry> sign_in;
    if (m_events.sign_in)
        sign_in.emplace(*m_events.sign_in);
    bool agreed = false;
    for (bool again = true; again;) {
        again = false;
        std::string error;
        std::unique_ptr<Connection> opened = connect(error);
        if (!opened) {
            if (m_events.shaken)
                m_events.shaken(error);
            if (!m_aborted && m_events.failed)
                m_events.failed(error);
            finish(1006, std::string(), false);
            return;
        }
        {
            std::lock_guard<std::mutex> const lock(m_connection_mutex);
            if (m_aborted) {
                opened->shutdown();
                return;
            }
            m_connection = std::move(opened);
        }
        // The handshake is waited for half a minute, as a page's connection
        // attempt is; after it, the socket waits as long as the server is quiet.
        m_connection->set_receive_timeout(30000);
        leftover.clear();
        agreed = handshake(leftover, protocol, why, sign_in ? &*sign_in : nullptr, again);
    }
    if (m_events.shaken)
        m_events.shaken(agreed ? std::string() : why);
    if (!agreed) {
        if (!m_aborted && m_events.failed)
            m_events.failed(why);
        finish(1006, std::string(), false);
        return;
    }
    m_connection->set_receive_timeout(0);
    m_open = true;
    if (m_close_sent) {
        // close() came while the handshake was in flight: fail it now.
        if (!m_aborted && m_events.failed)
            m_events.failed("closed before the connection was established");
        finish(1006, std::string(), false);
        return;
    }
    m_writer = std::thread([this] { write_frames(); });
    if (!m_aborted && m_events.open)
        m_events.open(protocol);
    read_frames(std::move(leftover));
}

std::unique_ptr<Connection> WebSocket::connect(std::string& error)
{
    bool const secure = m_request.url.scheme == "wss";
    std::uint16_t const port = m_request.url.port.value_or(secure ? 443 : 80);
    // Through a proxy it is always a tunnel: a proxy that forwards requests
    // would not pass the frames that follow the handshake.
    std::optional<Connection> opened = Connection::open_by_route(proxies_for(secure, m_request.url.host, port), m_request.url.host, port,
        secure, error, nullptr, false, true);
    return opened ? std::make_unique<Connection>(std::move(*opened)) : nullptr;
}

bool WebSocket::handshake(std::vector<std::uint8_t>& leftover, std::string& protocol, std::string& why, SignInTry* sign_in, bool& again)
{
    Url const& url = m_request.url;
    std::uint8_t nonce[16];
    platform::fill_random(nonce);
    std::string const key = base64_encode(nonce);
    std::string target = url.serialize_path();
    if (target.empty())
        target = "/";
    if (url.query)
        target += "?" + *url.query;
    std::string host = url.serialize_host();
    if (url.port)
        host += ":" + std::to_string(*url.port);
    std::vector<Header> fields;
    fields.push_back({ "Pragma", "no-cache" });
    fields.push_back({ "Cache-Control", "no-cache" });
    if (!m_request.user_agent.empty())
        fields.push_back({ "User-Agent", m_request.user_agent });
    fields.push_back({ "Origin", m_request.origin });
    fields.push_back({ "Accept-Encoding", "gzip, deflate, br" });
    fields.push_back({ "Accept-Language", std::string(accept_language()) });
    if (!m_request.cookie.empty())
        fields.push_back({ "Cookie", m_request.cookie });
    if (!m_request.protocols.empty()) {
        std::string list;
        for (std::string const& name : m_request.protocols)
            list += (list.empty() ? "" : ", ") + name;
        fields.push_back({ "Sec-WebSocket-Protocol", list });
    }
    if (m_events.edit_request) {
        if (std::optional<std::string> refused = m_events.edit_request(fields)) {
            why = std::move(*refused);
            return false;
        }
    }
    if (std::optional<SignInTry::Sent> signing = sign_in ? sign_in->authorization(url, "GET", target, nullptr) : std::nullopt) {
        bool const there = find_header(fields, "authorization") != nullptr;
        if (signing->asked_for && there)
            std::erase_if(fields, [](Header const& field) { return lower(field.name) == "authorization"; });
        if (signing->asked_for || !there)
            fields.push_back({ "Authorization", std::move(signing->value) });
    }
    std::string request = "GET " + target + " HTTP/1.1\r\n";
    request += "Host: " + host + "\r\n";
    request += "Connection: Upgrade\r\n";
    request += "Upgrade: websocket\r\n";
    request += "Sec-WebSocket-Version: 13\r\n";
    request += "Sec-WebSocket-Key: " + key + "\r\n";
    for (Header const& field : fields)
        request += field.name + ": " + field.value + "\r\n";
    request += "\r\n";
    if (!m_connection->send_all(reinterpret_cast<std::uint8_t const*>(request.data()), request.size())) {
        why = "the request could not be sent";
        return false;
    }
    // The response's head, read up to its blank line; what follows it is
    // already frames.
    std::vector<std::uint8_t> buffer;
    std::size_t head_end = std::string::npos;
    while (head_end == std::string::npos) {
        std::uint8_t chunk[4096];
        std::ptrdiff_t const got = m_connection->receive(chunk, sizeof chunk);
        if (got <= 0) {
            why = "the server closed the connection during the handshake";
            return false;
        }
        buffer.insert(buffer.end(), chunk, chunk + got);
        std::string_view const seen(reinterpret_cast<char const*>(buffer.data()), buffer.size());
        head_end = seen.find("\r\n\r\n");
        if (head_end == std::string::npos && buffer.size() > 64 * 1024) {
            why = "the handshake response is too large";
            return false;
        }
    }
    std::string const head(reinterpret_cast<char const*>(buffer.data()), head_end);
    leftover.assign(buffer.begin() + static_cast<std::ptrdiff_t>(head_end + 4), buffer.end());
    std::vector<Header> headers;
    std::size_t line_start = 0;
    std::string status_line;
    while (line_start <= head.size()) {
        std::size_t const line_end = head.find("\r\n", line_start);
        std::string_view const line = std::string_view(head).substr(line_start, line_end == std::string::npos ? std::string::npos : line_end - line_start);
        if (status_line.empty() && line_start == 0) {
            status_line = std::string(line);
        } else if (!line.empty()) {
            std::size_t const colon = line.find(':');
            if (colon != std::string_view::npos)
                headers.push_back(Header { std::string(trim(line.substr(0, colon))), std::string(trim(line.substr(colon + 1))) });
        }
        if (line_end == std::string::npos)
            break;
        line_start = line_end + 2;
    }
    ResponseHead shown;
    {
        std::string_view line(status_line);
        shown.version = line.starts_with("HTTP/1.0") ? "HTTP/1.0" : "HTTP/1.1";
        line.remove_prefix(std::min(line.size(), line.find(' ')));
        line = trim(line);
        for (char const c : line.substr(0, 3))
            shown.status = c >= '0' && c <= '9' ? shown.status * 10 + (c - '0') : 0;
        shown.status_text = std::string(trim(line.substr(std::min<std::size_t>(line.size(), 3))));
        shown.address = m_connection->peer();
        shown.headers = headers;
    }
    int const status = shown.status; // the server's own
    if (m_events.edit_response) {
        if (std::optional<std::string> refused = m_events.edit_response(shown)) {
            why = std::move(*refused);
            return false;
        }
        headers = shown.headers;
    }
    for (Header const& header : headers) {
        if (lower(header.name) == "set-cookie" && m_events.set_cookie)
            m_events.set_cookie(header.value);
    }
    if (status == 401 && shown.status == 401 && sign_in && !m_aborted && !m_close_sent) {
        switch (sign_in->challenged(url, shown, why)) {
        case SignInTry::Next::Refused: return false;
        case SignInTry::Next::Again: again = true; return false;
        case SignInTry::Next::Stays: break;
        }
    }
    // RFC 6455 §4.1, the client's checks of the server's answer.
    std::size_t const first_space = status_line.find(' ');
    if (first_space == std::string::npos || status_line.compare(first_space + 1, 3, "101") != 0) {
        why = "the server answered " + status_line.substr(first_space == std::string::npos ? 0 : first_space + 1) + " instead of switching protocols";
        return false;
    }
    auto const value_of = [&](std::string_view name) -> std::optional<std::string> {
        for (Header const& header : headers) {
            if (lower(header.name) == name)
                return header.value;
        }
        return std::nullopt;
    };
    std::optional<std::string> const upgrade = value_of("upgrade");
    if (!upgrade || lower(*upgrade) != "websocket") {
        why = "the server did not upgrade to websocket";
        return false;
    }
    std::optional<std::string> const connection = value_of("connection");
    if (!connection || lower(*connection).find("upgrade") == std::string::npos) {
        why = "the server's Connection header does not say upgrade";
        return false;
    }
    std::string const expected_source = key + std::string(accept_guid);
    crypto::Sha1::Digest const digest = crypto::Sha1::hash(std::span<std::uint8_t const>(reinterpret_cast<std::uint8_t const*>(expected_source.data()), expected_source.size()));
    std::optional<std::string> const accept = value_of("sec-websocket-accept");
    if (!accept || *accept != base64_encode(digest)) {
        why = "the server's Sec-WebSocket-Accept is wrong";
        return false;
    }
    if (std::optional<std::string> const extensions = value_of("sec-websocket-extensions"); extensions && !trim(*extensions).empty()) {
        why = "the server chose an extension that was not offered";
        return false;
    }
    if (std::optional<std::string> const chosen = value_of("sec-websocket-protocol")) {
        if (std::find(m_request.protocols.begin(), m_request.protocols.end(), *chosen) == m_request.protocols.end()) {
            why = "the server chose a subprotocol that was not offered";
            return false;
        }
        protocol = *chosen;
    } else if (!m_request.protocols.empty()) {
        // The browsers fail a connection whose server picks none of the
        // protocols the page asked for.
        why = "the server chose none of the subprotocols";
        return false;
    }
    return true;
}

bool WebSocket::queue_frame(std::uint8_t opcode, std::span<std::uint8_t const> payload)
{
    Outgoing out { masked_frame(opcode, payload), opcode, payload.size() };
    {
        std::lock_guard<std::mutex> const lock(m_queue_mutex);
        if (m_writing_over)
            return false;
        if (opcode == ws::op_pong) {
            // Only the latest ping needs its answer (§5.5.3), so a server
            // that pings without reading piles nothing up here.
            m_pong = std::move(out);
        } else {
            bool const message = opcode != ws::op_close;
            if (message && m_queued + payload.size() > max_queued)
                return false;
            if (message)
                m_queued += payload.size();
            m_queue.push_back(std::move(out));
        }
    }
    m_queue_changed.notify_all();
    return true;
}

// The writer's thread: what is queued goes out in order, an answer to a ping
// before the next message, and the close frame last.
void WebSocket::write_frames()
{
    std::unique_lock<std::mutex> lock(m_queue_mutex);
    for (;;) {
        m_queue_changed.wait(lock, [this] { return m_writing_over || m_pong || !m_queue.empty(); });
        if (m_writing_over)
            return;
        Outgoing out;
        if (m_pong) {
            out = std::move(*m_pong);
            m_pong.reset();
        } else {
            out = std::move(m_queue.front());
            m_queue.pop_front();
        }
        m_writing = true;
        lock.unlock();
        bool const sent = m_connection->send_all(out.frame.data(), out.frame.size());
        bool const message = out.opcode == ws::op_text || out.opcode == ws::op_binary;
        if (sent && message && !m_aborted && m_events.sent)
            m_events.sent(out.size);
        if (!sent)
            m_connection->shutdown(); // which the reader sees as the connection's end
        else if (out.opcode == ws::op_close)
            m_connection->set_receive_timeout(10000); // the server has a while to answer
        lock.lock();
        m_writing = false;
        if (message)
            m_queued -= out.size;
        if (!sent || out.opcode == ws::op_close) {
            m_writing_over = true;
            m_queue.clear();
            m_pong.reset();
        }
        m_queue_changed.notify_all();
    }
}

void WebSocket::read_frames(std::vector<std::uint8_t> leftover)
{
    ws::FrameReader reader;
    reader.feed(leftover);
    leftover = {};
    for (;;) {
        while (std::optional<ws::Incoming> incoming = reader.next()) {
            switch (incoming->opcode) {
            case ws::op_ping:
                if (!m_close_sent)
                    queue_frame(ws::op_pong, incoming->data);
                break;
            case ws::op_pong:
                break;
            case ws::op_close:
                // Answered with the same code when this end has not closed yet.
                if (!m_close_sent.exchange(true))
                    queue_frame(ws::op_close, close_body(incoming->code == 1005 ? std::nullopt : std::optional<int>(incoming->code), std::string()));
                finish(incoming->code, std::move(incoming->reason), true);
                return;
            default:
                if (!m_aborted && !m_close_sent && m_events.message)
                    m_events.message(incoming->opcode == ws::op_binary, std::move(incoming->data));
                if (!m_aborted && m_events.backlog)
                    m_events.backlog->wait_for_room();
                break;
            }
            if (m_aborted)
                break;
        }
        if (!reader.error().empty()) {
            // The connection is failed (RFC 6455 §7.1.7): a close frame with
            // the code, when one can still be sent, then the page is told.
            if (!m_close_sent.exchange(true))
                queue_frame(ws::op_close, close_body(reader.error_code(), std::string()));
            if (!m_aborted && m_events.failed)
                m_events.failed(reader.error());
            finish(1006, std::string(), false);
            return;
        }
        std::uint8_t chunk[16384];
        std::ptrdiff_t const got = m_aborted ? 0 : m_connection->receive(chunk, sizeof chunk);
        if (got <= 0) {
            finish(1006, std::string(), false);
            return;
        }
        reader.feed(std::span<std::uint8_t const>(chunk, static_cast<std::size_t>(got)));
    }
}

bool WebSocket::send(bool binary, std::span<std::uint8_t const> data)
{
    if (!m_open || m_close_sent)
        return false;
    if (queue_frame(binary ? ws::op_binary : ws::op_text, data))
        return true;
    // No room for it: the message is lost, so the connection is too (HTML's
    // "flag the WebSocket as full and then close" it).
    std::lock_guard<std::mutex> const lock(m_connection_mutex);
    if (m_connection)
        m_connection->shutdown();
    return false;
}

void WebSocket::close(std::optional<int> code, std::string const& reason)
{
    if (!m_open) {
        // Still connecting: fail it; the reader says so when it notices.
        m_close_sent = true;
        std::lock_guard<std::mutex> const lock(m_connection_mutex);
        if (m_connection)
            m_connection->shutdown();
        return;
    }
    if (!m_close_sent.exchange(true))
        queue_frame(ws::op_close, close_body(code, reason));
}

void WebSocket::abort()
{
    m_aborted = true;
    {
        std::lock_guard<std::mutex> const lock(m_connection_mutex);
        if (m_connection)
            m_connection->shutdown();
    }
    // (Under its lock, so that a wait about to begin sees it.)
    { std::lock_guard<std::mutex> const lock(m_queue_mutex); }
    m_queue_changed.notify_all();
}

void WebSocket::finish(int code, std::string reason, bool clean)
{
    if (m_finished.exchange(true))
        return;
    m_open = false;
    {
        // The close frame has a moment to go out, if the server reads at all.
        std::unique_lock<std::mutex> lock(m_queue_mutex);
        if (m_writer.joinable())
            m_queue_changed.wait_for(lock, std::chrono::seconds(2), [this] { return m_aborted || m_writing_over || (!m_writing && !m_pong && m_queue.empty()); });
        m_writing_over = true;
    }
    m_queue_changed.notify_all();
    {
        std::lock_guard<std::mutex> const lock(m_connection_mutex);
        if (m_connection)
            m_connection->shutdown();
    }
    if (m_writer.joinable())
        m_writer.join();
    if (!m_aborted && m_events.closed)
        m_events.closed(code, std::move(reason), clean);
}

void Backlog::add(std::size_t bytes)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_bytes += bytes;
}

void Backlog::take(std::size_t bytes)
{
    std::function<void(std::size_t)> told;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_bytes -= std::min(bytes, m_bytes);
        told = m_on_take;
    }
    m_changed.notify_all();
    if (told)
        told(bytes);
}

void Backlog::set_on_take(std::function<void(std::size_t bytes)> told)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_on_take = std::move(told);
}

void Backlog::end()
{
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_ended = true;
    }
    m_changed.notify_all();
}

void Backlog::wait_for_room()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_changed.wait(lock, [this] { return m_ended || m_bytes < most; });
}

}
