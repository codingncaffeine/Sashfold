#include "crypto/Sha3.h"

namespace sashfold::crypto {

namespace {

// FIPS 202 §3.2.5: the round constants of ι, and §3.2.2: the rotation
// offsets of ρ, laid out by lane index x + 5y.
constexpr std::uint64_t round_constants[24] = {
    0x0000000000000001ull, 0x0000000000008082ull, 0x800000000000808aull, 0x8000000080008000ull,
    0x000000000000808bull, 0x0000000080000001ull, 0x8000000080008081ull, 0x8000000000008009ull,
    0x000000000000008aull, 0x0000000000000088ull, 0x0000000080008009ull, 0x000000008000000aull,
    0x000000008000808bull, 0x800000000000008bull, 0x8000000000008089ull, 0x8000000000008003ull,
    0x8000000000008002ull, 0x8000000000000080ull, 0x000000000000800aull, 0x800000008000000aull,
    0x8000000080008081ull, 0x8000000000008080ull, 0x0000000080000001ull, 0x8000000080008008ull,
};

constexpr unsigned rotations[25] = {
    0, 1, 62, 28, 27,
    36, 44, 6, 55, 20,
    3, 10, 43, 25, 39,
    41, 45, 15, 21, 8,
    18, 2, 61, 56, 14,
};

constexpr std::uint64_t rotl(std::uint64_t value, unsigned by)
{
    return by == 0 ? value : (value << by) | (value >> (64 - by));
}

} // namespace

void keccak_f1600(std::array<std::uint64_t, 25>& a)
{
    for (std::uint64_t const constant : round_constants) {
        // θ
        std::uint64_t c[5];
        for (int x = 0; x < 5; ++x)
            c[x] = a[x] ^ a[x + 5] ^ a[x + 10] ^ a[x + 15] ^ a[x + 20];
        for (int x = 0; x < 5; ++x) {
            std::uint64_t const d = c[(x + 4) % 5] ^ rotl(c[(x + 1) % 5], 1);
            for (int y = 0; y < 25; y += 5)
                a[static_cast<std::size_t>(x + y)] ^= d;
        }
        // ρ and π: lane (x, y) moves to (y, 2x + 3y) rotated by its offset.
        std::uint64_t b[25];
        for (int x = 0; x < 5; ++x) {
            for (int y = 0; y < 5; ++y) {
                int const from = x + 5 * y;
                int const to = y + 5 * ((2 * x + 3 * y) % 5);
                b[to] = rotl(a[static_cast<std::size_t>(from)], rotations[from]);
            }
        }
        // χ
        for (int y = 0; y < 25; y += 5) {
            for (int x = 0; x < 5; ++x)
                a[static_cast<std::size_t>(x + y)] = b[x + y] ^ (~b[(x + 1) % 5 + y] & b[(x + 2) % 5 + y]);
        }
        // ι
        a[0] ^= constant;
    }
}

KeccakSponge::KeccakSponge(std::size_t rate, std::uint8_t suffix)
    : m_rate(rate)
    , m_suffix(suffix)
{
}

namespace {

void xor_byte(std::array<std::uint64_t, 25>& state, std::size_t index, std::uint8_t value)
{
    state[index / 8] ^= static_cast<std::uint64_t>(value) << (8 * (index % 8));
}

std::uint8_t byte_of(std::array<std::uint64_t, 25> const& state, std::size_t index)
{
    return static_cast<std::uint8_t>(state[index / 8] >> (8 * (index % 8)));
}

} // namespace

void KeccakSponge::absorb(std::span<std::uint8_t const> data)
{
    for (std::uint8_t const byte : data) {
        xor_byte(m_state, m_offset, byte);
        if (++m_offset == m_rate) {
            keccak_f1600(m_state);
            m_offset = 0;
        }
    }
}

void KeccakSponge::squeeze(std::span<std::uint8_t> out)
{
    if (!m_squeezing) {
        // pad10*1 after the domain bits (FIPS 202 §5.1, §6.1, §6.2).
        xor_byte(m_state, m_offset, m_suffix);
        xor_byte(m_state, m_rate - 1, 0x80);
        keccak_f1600(m_state);
        m_offset = 0;
        m_squeezing = true;
    }
    for (std::uint8_t& byte : out) {
        if (m_offset == m_rate) {
            keccak_f1600(m_state);
            m_offset = 0;
        }
        byte = byte_of(m_state, m_offset++);
    }
}

std::array<std::uint8_t, 32> sha3_256(std::span<std::uint8_t const> data)
{
    KeccakSponge sponge(136, 0x06);
    sponge.absorb(data);
    std::array<std::uint8_t, 32> out {};
    sponge.squeeze(out);
    return out;
}

std::array<std::uint8_t, 64> sha3_512(std::span<std::uint8_t const> data)
{
    KeccakSponge sponge(72, 0x06);
    sponge.absorb(data);
    std::array<std::uint8_t, 64> out {};
    sponge.squeeze(out);
    return out;
}

} // namespace sashfold::crypto
