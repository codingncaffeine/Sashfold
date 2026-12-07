#pragma once
// ML-KEM-768 as FIPS 203 writes it: the module-lattice key-encapsulation
// mechanism, parameter set ML-KEM-768 (k = 3, η1 = η2 = 2, du = 10, dv = 4).
// First consumer: TLS's post-quantum hybrid group X25519MLKEM768, where the
// client makes a key pair, sends the encapsulation key and opens the
// server's ciphertext. Only the "internal" algorithms with their randomness
// passed in are here; the caller draws d, z and m from the system's
// generator. Nothing here is of our own design.
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace sashfold::crypto {

constexpr std::size_t mlkem768_encapsulation_key_size = 1184;
constexpr std::size_t mlkem768_decapsulation_key_size = 2400;
constexpr std::size_t mlkem768_ciphertext_size = 1088;
constexpr std::size_t mlkem_shared_secret_size = 32;

using MlKem768EncapsulationKey = std::array<std::uint8_t, mlkem768_encapsulation_key_size>;
using MlKem768DecapsulationKey = std::array<std::uint8_t, mlkem768_decapsulation_key_size>;
using MlKem768Ciphertext = std::array<std::uint8_t, mlkem768_ciphertext_size>;
using MlKemSharedSecret = std::array<std::uint8_t, mlkem_shared_secret_size>;

struct MlKem768KeyPair {
    MlKem768EncapsulationKey encapsulation_key {};
    MlKem768DecapsulationKey decapsulation_key {};
};

// ML-KEM.KeyGen_internal (Algorithm 16) from the 32-byte seeds d and z.
MlKem768KeyPair mlkem768_keygen(std::span<std::uint8_t const, 32> d, std::span<std::uint8_t const, 32> z);

// ML-KEM.Encaps_internal (Algorithm 17) with the 32-byte message m; nullopt
// when the encapsulation key fails the modulus check (§7.2).
struct MlKem768Encapsulation {
    MlKemSharedSecret shared_secret {};
    MlKem768Ciphertext ciphertext {};
};
std::optional<MlKem768Encapsulation> mlkem768_encapsulate(std::span<std::uint8_t const> encapsulation_key,
    std::span<std::uint8_t const, 32> m);

// ML-KEM.Decaps_internal (Algorithm 18): the shared secret, or — for a
// ciphertext that does not re-encrypt to itself — the implicit rejection
// value, in constant time either way. nullopt only for inputs of the wrong
// size.
std::optional<MlKemSharedSecret> mlkem768_decapsulate(std::span<std::uint8_t const> decapsulation_key,
    std::span<std::uint8_t const> ciphertext);

} // namespace sashfold::crypto
