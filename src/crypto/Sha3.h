#pragma once
// SHA-3 and SHAKE as FIPS 202 writes them: the Keccak-f[1600] permutation,
// the sponge over it, the fixed-length hashes SHA3-256 and SHA3-512, and the
// extendable-output functions SHAKE128 and SHAKE256, which may be squeezed a
// piece at a time. First consumer: ML-KEM (FIPS 203), whose hashes, PRF and
// matrix sampling are these. The vectors in tests/test_crypto.cpp are the
// standard's.
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace sashfold::crypto {

// Keccak-f[1600] on the state as FIPS 202 §3.1.2 lays it out: lane
// (x, y) at index x + 5y, each lane little-endian.
void keccak_f1600(std::array<std::uint64_t, 25>& state);

// The sponge with a rate of `rate` bytes and the domain separation bits
// `suffix` (0x06 for SHA-3, 0x1f for SHAKE) that FIPS 202 §6 pads with.
class KeccakSponge {
public:
    KeccakSponge(std::size_t rate, std::uint8_t suffix);
    void absorb(std::span<std::uint8_t const> data);
    // The first call pads and ends absorbing; later calls go on squeezing.
    void squeeze(std::span<std::uint8_t> out);

private:
    std::array<std::uint64_t, 25> m_state {};
    std::size_t m_rate;
    std::uint8_t m_suffix;
    std::size_t m_offset = 0; // bytes absorbed into, or squeezed from, the current block
    bool m_squeezing = false;
};

std::array<std::uint8_t, 32> sha3_256(std::span<std::uint8_t const> data);
std::array<std::uint8_t, 64> sha3_512(std::span<std::uint8_t const> data);

// SHAKE128 (rate 168) and SHAKE256 (rate 136).
class Shake128 : public KeccakSponge {
public:
    Shake128()
        : KeccakSponge(168, 0x1f)
    {
    }
};

class Shake256 : public KeccakSponge {
public:
    Shake256()
        : KeccakSponge(136, 0x1f)
    {
    }
};

} // namespace sashfold::crypto
