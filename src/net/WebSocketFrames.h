#pragma once
// What a WebSocket server sends after the handshake (RFC 6455 §5), read from
// bytes that come in any pieces: each frame checked, a message put together
// from its fragments, its text checked as UTF-8. It holds no more than the
// message and the frame it is in the middle of.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace sashfold::net::ws {

constexpr std::uint8_t op_continuation = 0x0;
constexpr std::uint8_t op_text = 0x1;
constexpr std::uint8_t op_binary = 0x2;
constexpr std::uint8_t op_close = 0x8;
constexpr std::uint8_t op_ping = 0x9;
constexpr std::uint8_t op_pong = 0xA;

// The largest message put together before the connection is failed with
// 1009 (message too big).
constexpr std::size_t max_message = std::size_t { 64 } << 20;

struct Incoming {
    std::uint8_t opcode = op_text; // text, binary, close, ping or pong
    std::vector<std::uint8_t> data; // a message's bytes, or a ping's
    int code = 1005; // a close's: 1005 when it gave none
    std::string reason;
};

class FrameReader {
public:
    void feed(std::span<std::uint8_t const> bytes);
    // The next whole message or control frame; nothing when more bytes are
    // needed, or when the server broke a rule: then error() says which and
    // error_code() is what the connection is closed with.
    std::optional<Incoming> next();
    std::string const& error() const { return m_error; }
    int error_code() const { return m_error_code; }
    // The bytes it keeps room for, for the tests.
    std::size_t held() const { return m_buffer.capacity() + m_message.capacity(); }

private:
    std::nullopt_t fail(int code, char const* why);

    std::vector<std::uint8_t> m_buffer;
    std::size_t m_at = 0; // where the first frame not read yet starts
    std::vector<std::uint8_t> m_message;
    std::uint8_t m_message_opcode = 0;
    bool m_in_message = false;
    std::string m_error;
    int m_error_code = 0;
};

}
