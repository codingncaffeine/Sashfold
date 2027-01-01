#include "net/WebSocketFrames.h"

#include <utility>

namespace sashfold::net::ws {

namespace {

// Whether the bytes are well-formed UTF-8 (no overlongs, no surrogates,
// nothing past U+10FFFF), as a text message must be (RFC 6455 §8.1).
bool valid_utf8(std::span<std::uint8_t const> bytes)
{
    std::size_t i = 0;
    while (i < bytes.size()) {
        std::uint8_t const c = bytes[i];
        if (c < 0x80) {
            ++i;
            continue;
        }
        std::size_t length = 0;
        std::uint32_t code = 0;
        std::uint32_t minimum = 0;
        if ((c & 0xE0) == 0xC0) {
            length = 2;
            code = c & 0x1Fu;
            minimum = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            length = 3;
            code = c & 0x0Fu;
            minimum = 0x800;
        } else if ((c & 0xF8) == 0xF0) {
            length = 4;
            code = c & 0x07u;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (i + length > bytes.size())
            return false;
        for (std::size_t k = 1; k < length; ++k) {
            if ((bytes[i + k] & 0xC0) != 0x80)
                return false;
            code = (code << 6) | (bytes[i + k] & 0x3Fu);
        }
        if (code < minimum || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
            return false;
        i += length;
    }
    return true;
}

bool valid_close_code(int code)
{
    return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1011) || (code >= 3000 && code <= 4999);
}

}

void FrameReader::feed(std::span<std::uint8_t const> bytes)
{
    // What has been read goes first, whenever it is at least half of what is
    // held: a server whose pieces never end where a frame does would
    // otherwise make this grow for as long as the socket is open.
    if (m_at > 0 && m_at >= m_buffer.size() - m_at) {
        m_buffer.erase(m_buffer.begin(), m_buffer.begin() + static_cast<std::ptrdiff_t>(m_at));
        m_at = 0;
        // And the room one large message needed is not kept for the small ones.
        if (m_buffer.capacity() > (std::size_t { 1 } << 20) && m_buffer.size() < m_buffer.capacity() / 4)
            m_buffer.shrink_to_fit();
    }
    m_buffer.insert(m_buffer.end(), bytes.begin(), bytes.end());
}

std::nullopt_t FrameReader::fail(int code, char const* why)
{
    m_error_code = code;
    m_error = why;
    return std::nullopt;
}

std::optional<Incoming> FrameReader::next()
{
    while (m_error.empty()) {
        std::span<std::uint8_t const> const rest = std::span<std::uint8_t const>(m_buffer).subspan(m_at);
        if (rest.size() < 2)
            return std::nullopt;
        bool const fin = (rest[0] & 0x80) != 0;
        std::uint8_t const opcode = rest[0] & 0x0F;
        if ((rest[0] & 0x70) != 0)
            return fail(1002, "a frame set a reserved bit");
        if ((rest[1] & 0x80) != 0)
            return fail(1002, "the server masked a frame");
        std::uint64_t length = rest[1] & 0x7F;
        std::size_t header = 2;
        if (length >= 126) {
            header = length == 126 ? 4 : 10;
            if (rest.size() < header)
                return std::nullopt;
            length = 0;
            for (std::size_t k = 2; k < header; ++k)
                length = (length << 8) | rest[k];
        }
        bool const control = (opcode & 0x08) != 0;
        if (control && (length > 125 || !fin))
            return fail(1002, "a control frame was fragmented or too long");
        if (length > max_message || (!control && m_message.size() + length > max_message))
            return fail(1009, "a message was too big");
        if (rest.size() < header + static_cast<std::size_t>(length))
            return std::nullopt;
        std::span<std::uint8_t const> const payload = rest.subspan(header, static_cast<std::size_t>(length));
        m_at += header + payload.size();
        switch (opcode) {
        case op_continuation:
        case op_text:
        case op_binary: {
            if (opcode == op_continuation && !m_in_message)
                return fail(1002, "a continuation came with no message to continue");
            if (opcode != op_continuation && m_in_message)
                return fail(1002, "a new message began before the last one ended");
            if (opcode != op_continuation) {
                m_message_opcode = opcode;
                m_in_message = true;
            }
            m_message.insert(m_message.end(), payload.begin(), payload.end());
            if (!fin)
                break;
            m_in_message = false;
            if (m_message_opcode == op_text && !valid_utf8(m_message))
                return fail(1007, "a text message was not UTF-8");
            Incoming whole;
            whole.opcode = m_message_opcode;
            whole.data = std::exchange(m_message, {});
            return whole;
        }
        case op_ping:
        case op_pong: {
            Incoming control_frame;
            control_frame.opcode = opcode;
            control_frame.data.assign(payload.begin(), payload.end());
            return control_frame;
        }
        case op_close: {
            Incoming closing;
            closing.opcode = op_close;
            if (payload.size() == 1)
                return fail(1002, "a close frame had a one-byte body");
            if (payload.size() >= 2) {
                closing.code = (payload[0] << 8) | payload[1];
                if (!valid_close_code(closing.code))
                    return fail(1002, "a close frame had an invalid code");
                if (!valid_utf8(payload.subspan(2)))
                    return fail(1007, "a close frame's reason was not UTF-8");
                closing.reason.assign(reinterpret_cast<char const*>(payload.data() + 2), payload.size() - 2);
            }
            return closing;
        }
        default:
            return fail(1002, "a frame had an unknown opcode");
        }
    }
    return std::nullopt;
}

}
