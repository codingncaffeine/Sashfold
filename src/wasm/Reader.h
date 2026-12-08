#pragma once

// Reads the binary format's values (§5.2): LEB128 integers of every width
// the format uses, with the spec's limits on their length and unused bits,
// bytes, and names (UTF-8, validated). A failure leaves a message and the
// reader stops: every later read fails too.

#include <cstdint>
#include <span>
#include <string>

namespace sashfold::wasm {

class Reader {
public:
    Reader(std::span<std::uint8_t const> bytes, std::size_t base = 0)
        : m_bytes(bytes)
        , m_base(base)
    {
    }

    bool ok() const { return m_error.empty(); }
    std::string const& error() const { return m_error; }
    std::size_t position() const { return m_pos; }      // within this reader
    std::size_t offset() const { return m_base + m_pos; } // within the module
    std::size_t remaining() const { return m_bytes.size() - m_pos; }
    bool at_end() const { return m_pos >= m_bytes.size(); }
    std::uint8_t const* here() const { return m_bytes.data() + m_pos; }

    bool fail(std::string message)
    {
        if (m_error.empty()) {
            m_error = std::move(message);
            m_error_offset = offset();
        }
        m_pos = m_bytes.size();
        return false;
    }
    std::size_t error_offset() const { return m_error_offset; }

    std::uint8_t byte()
    {
        if (m_pos >= m_bytes.size()) {
            fail("unexpected end");
            return 0;
        }
        return m_bytes[m_pos++];
    }
    std::uint8_t peek() const { return m_pos < m_bytes.size() ? m_bytes[m_pos] : 0; }

    std::uint32_t u32() { return static_cast<std::uint32_t>(unsigned_leb(32)); }
    std::uint64_t u64() { return unsigned_leb(64); }
    std::int32_t s32() { return static_cast<std::int32_t>(signed_leb(32)); }
    std::int64_t s33() { return signed_leb(33); }
    std::int64_t s64() { return signed_leb(64); }

    std::uint32_t fixed32()
    {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i)
            v |= std::uint32_t { byte() } << (8 * i);
        return v;
    }
    std::uint64_t fixed64()
    {
        std::uint64_t v = 0;
        for (int i = 0; i < 8; ++i)
            v |= std::uint64_t { byte() } << (8 * i);
        return v;
    }

    std::span<std::uint8_t const> take(std::size_t n)
    {
        if (n > remaining()) {
            fail("unexpected end");
            return {};
        }
        auto const out = m_bytes.subspan(m_pos, n);
        m_pos += n;
        return out;
    }

    // A name (§5.2.4): a byte vector that must be valid UTF-8.
    std::string name()
    {
        std::uint32_t const n = u32();
        if (!ok())
            return {};
        auto const raw = take(n);
        if (!ok())
            return {};
        if (!valid_utf8(raw)) {
            fail("malformed UTF-8 encoding");
            return {};
        }
        return std::string(raw.begin(), raw.end());
    }

    static bool valid_utf8(std::span<std::uint8_t const> s)
    {
        std::size_t i = 0;
        while (i < s.size()) {
            std::uint8_t const c = s[i];
            if (c < 0x80) {
                ++i;
                continue;
            }
            int n = 0;
            std::uint32_t cp = 0;
            if ((c & 0xE0) == 0xC0) {
                n = 1;
                cp = c & 0x1F;
            } else if ((c & 0xF0) == 0xE0) {
                n = 2;
                cp = c & 0x0F;
            } else if ((c & 0xF8) == 0xF0) {
                n = 3;
                cp = c & 0x07;
            } else {
                return false;
            }
            for (int k = 1; k <= n; ++k) {
                if (i + k >= s.size() || (s[i + k] & 0xC0) != 0x80)
                    return false;
                cp = (cp << 6) | (s[i + k] & 0x3F);
            }
            if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                return false;
            i += n + 1;
        }
        return true;
    }

private:
    std::uint64_t unsigned_leb(int bits)
    {
        std::uint64_t result = 0;
        int shift = 0;
        int const max_bytes = (bits + 6) / 7;
        for (int i = 0; i < max_bytes; ++i) {
            std::uint8_t const b = byte();
            if (!ok())
                return 0;
            if (i == max_bytes - 1) {
                // The last byte may use only the bits left; the rest must be zero.
                int const used = bits - shift;
                if ((b & 0x80) != 0) {
                    fail("integer representation too long");
                    return 0;
                }
                if (used < 7 && (b >> used) != 0) {
                    fail("integer too large");
                    return 0;
                }
            }
            result |= std::uint64_t { static_cast<std::uint8_t>(b & 0x7F) } << shift;
            if ((b & 0x80) == 0)
                return result;
            shift += 7;
        }
        return result;
    }

    std::int64_t signed_leb(int bits)
    {
        std::int64_t result = 0;
        int shift = 0;
        int const max_bytes = (bits + 6) / 7;
        for (int i = 0; i < max_bytes; ++i) {
            std::uint8_t const b = byte();
            if (!ok())
                return 0;
            if (i == max_bytes - 1) {
                if ((b & 0x80) != 0) {
                    fail("integer representation too long");
                    return 0;
                }
                // The unused high bits must all equal the sign bit.
                int const used = bits - shift; // bits of payload this byte holds, sign included
                if (used < 7) {
                    int const sign = (b >> (used - 1)) & 1;
                    int const rest = (b & 0x7F) >> used;
                    int const want = sign != 0 ? (0x7F >> used) : 0;
                    if (rest != want) {
                        fail("integer too large");
                        return 0;
                    }
                }
            }
            result |= static_cast<std::int64_t>(static_cast<std::uint64_t>(b & 0x7F) << shift);
            shift += 7;
            if ((b & 0x80) == 0) {
                if (shift < 64 && (b & 0x40) != 0)
                    result |= static_cast<std::int64_t>(~std::uint64_t { 0 } << shift);
                return result;
            }
        }
        return result;
    }

    std::span<std::uint8_t const> m_bytes;
    std::size_t m_base = 0;
    std::size_t m_pos = 0;
    std::string m_error;
    std::size_t m_error_offset = 0;
};

} // namespace sashfold::wasm
