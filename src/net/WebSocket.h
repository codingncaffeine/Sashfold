#pragma once
// A WebSocket client (RFC 6455) on a connection of its own: the opening
// handshake over HTTP/1.1 (a TLS connection offers only http/1.1, as the
// browsers' WebSocket over TLS does without the HTTP/2 extended CONNECT),
// then frames both ways — the client's masked, the server's checked, a
// message put together from its fragments, text checked as UTF-8, a ping
// answered, the closing handshake — until either end closes.
//
// One thread per socket reads: it connects, shakes hands and then waits on
// the connection, telling its owner what happens through the events below,
// on that thread. Another writes what the owner's thread has queued, so that
// nobody ever waits for a server that does not read.
// No extension is offered, so none is in use (permessage-deflate is not
// written); a server that answers with one is refused, as RFC 6455 says.
#include "net/Http.h"
#include "net/Url.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace sashfold::net {

class Connection;
class SignInTry;

// What a socket has handed its page and the page has not taken yet. The
// socket's thread waits here before it reads on, so a server that sends
// faster than the page listens is slowed down by its own connection instead
// of filling the memory.
class Backlog {
public:
    static constexpr std::size_t most = std::size_t { 16 } << 20;
    void add(std::size_t bytes);
    void take(std::size_t bytes); // no more than there is
    void end(); // nobody waits any more: the page is gone
    void wait_for_room();
    // Told of what is taken, on the thread that takes it: for a socket whose
    // server is read somewhere else, where the waiting is done.
    void set_on_take(std::function<void(std::size_t bytes)> told);

private:
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::size_t m_bytes = 0;
    bool m_ended = false;
    std::function<void(std::size_t)> m_on_take;
};

class WebSocket : public std::enable_shared_from_this<WebSocket> {
public:
    // The most that waits to be sent: a page that sends past it has lost its
    // connection.
    static constexpr std::size_t max_queued = std::size_t { 256 } << 20;

    struct Request {
        Url url; // ws: or wss:
        std::vector<std::string> protocols;
        std::string origin; // the page's, serialized
        std::string cookie; // the Cookie header for the URL, or empty
        std::string user_agent;
    };
    // Told on the socket's thread, in this order: open once the server has
    // agreed; a message for each that arrives; and closed last, always —
    // `clean` when the closing handshake completed, with the code and reason
    // the server gave (1005 for none, 1006 for a connection that ended
    // without one). failed comes before closed when the connection failed
    // (the page's "error" event). set_cookie is each Set-Cookie line of the
    // handshake's response.
    struct Events {
        std::function<void(std::string const& protocol)> open;
        std::function<void(bool binary, std::vector<std::uint8_t> data)> message;
        std::function<void(std::string const& why)> failed;
        std::function<void(int code, std::string reason, bool clean)> closed;
        std::function<void(std::string const& line)> set_cookie;
        // A message's bytes have gone out, told on the writer's thread.
        std::function<void(std::size_t bytes)> sent = {};
        // What the page has not taken yet, which the page counts: nothing
        // more is read from the server while there is no room in it.
        std::shared_ptr<Backlog> backlog = {};
        // Asked first of all, on the socket's thread, whether it may go and
        // where: it may give the request another address. A refusal fails
        // the connection before there is one.
        std::function<std::optional<std::string>(Request& request)> ahead = {};
        // The handshake, shown to whoever may change it, on the socket's
        // thread: the request's fields but for the ones that make it one,
        // and the head of its answer. A refusal fails the connection. Then
        // how it went: nothing for a socket that is open, or what failed.
        std::function<std::optional<std::string>(std::vector<Header>& fields)> edit_request = {};
        std::function<std::optional<std::string>(ResponseHead& head)> edit_response = {};
        std::function<void(std::string const& error)> shaken = {};
        // How it signs in where the server answers the handshake with a 401
        // (net/HttpAuth.h): the handshake is then made again, on a new
        // connection.
        std::shared_ptr<SignInWays const> sign_in = {};
    };

    static std::shared_ptr<WebSocket> start(Request request, Events events);
    virtual ~WebSocket();
    WebSocket(WebSocket const&) = delete;
    WebSocket& operator=(WebSocket const&) = delete;

    // A message queued to be sent whole, without waiting; false when the
    // socket is not open (any more), or when more than max_queued would wait,
    // which ends the connection.
    virtual bool send(bool binary, std::span<std::uint8_t const> data);
    // Begins the closing handshake (RFC 6455 §7.1.2) with this code and
    // reason, or fails a connection still opening; closed follows.
    virtual void close(std::optional<int> code, std::string const& reason);
    // Ends at once, telling nobody: the owner is going away.
    virtual void abort();

protected:
    // For a socket that is open somewhere else, and only asked for from here.
    WebSocket();

private:
    WebSocket(Request request, Events events);
    void run();
    std::unique_ptr<Connection> connect(std::string& error);
    // `again`: it is to be made again, signed in.
    bool handshake(std::vector<std::uint8_t>& leftover, std::string& protocol, std::string& why, SignInTry* sign_in, bool& again);
    void read_frames(std::vector<std::uint8_t> leftover);
    bool queue_frame(std::uint8_t opcode, std::span<std::uint8_t const> payload);
    void write_frames();
    void finish(int code, std::string reason, bool clean);

    Request m_request;
    Events m_events;
    std::thread m_thread;
    std::thread m_writer; // from the handshake's end until finish
    struct Outgoing {
        std::vector<std::uint8_t> frame;
        std::uint8_t opcode = 0;
        std::size_t size = 0; // of the payload
    };
    std::mutex m_queue_mutex; // guards these, up to m_writing_over
    std::condition_variable m_queue_changed;
    std::deque<Outgoing> m_queue;
    std::optional<Outgoing> m_pong;
    std::size_t m_queued = 0; // the messages' bytes not sent yet
    bool m_writing = false;
    bool m_writing_over = false;
    std::unique_ptr<Connection> m_connection;
    std::mutex m_connection_mutex; // guards m_connection's arrival and shutdown
    std::atomic<bool> m_open { false };
    std::atomic<bool> m_close_sent { false };
    std::atomic<bool> m_aborted { false };
    std::atomic<bool> m_finished { false };
};

}
