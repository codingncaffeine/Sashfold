#include "crypto/MlKem.h"

#include "crypto/Sha3.h"

#include <algorithm>
#include <vector>

namespace sashfold::crypto {

namespace {

constexpr int n = 256;
constexpr int q = 3329;
constexpr int k = 3;
constexpr int eta1 = 2;
constexpr int eta2 = 2;
constexpr int du = 10;
constexpr int dv = 4;

using Poly = std::array<std::int32_t, n>; // coefficients in [0, q)
using Vec = std::array<Poly, k>;
using Matrix = std::array<Vec, k>; // [i][j]

std::int32_t reduce(std::int64_t value)
{
    std::int64_t r = value % q;
    return static_cast<std::int32_t>(r < 0 ? r + q : r);
}

std::int32_t power(std::int32_t base, int exponent)
{
    std::int64_t result = 1;
    std::int64_t b = base;
    while (exponent > 0) {
        if (exponent & 1)
            result = result * b % q;
        b = b * b % q;
        exponent >>= 1;
    }
    return static_cast<std::int32_t>(result);
}

int bit_reverse7(int value)
{
    int out = 0;
    for (int i = 0; i < 7; ++i)
        out |= ((value >> i) & 1) << (6 - i);
    return out;
}

// ζ^BitRev7(i) for the NTT (§4.3), and ζ^(2·BitRev7(i)+1) for the base
// case products (§4.3.1), with ζ = 17.
struct Tables {
    std::array<std::int32_t, 128> zetas {};
    std::array<std::int32_t, 128> gammas {};
    Tables()
    {
        for (int i = 0; i < 128; ++i) {
            zetas[static_cast<std::size_t>(i)] = power(17, bit_reverse7(i));
            gammas[static_cast<std::size_t>(i)] = power(17, 2 * bit_reverse7(i) + 1);
        }
    }
};

Tables const& tables()
{
    static Tables const made;
    return made;
}

// Algorithm 9.
void ntt(Poly& f)
{
    Tables const& t = tables();
    int i = 1;
    for (int len = 128; len >= 2; len /= 2) {
        for (int start = 0; start < n; start += 2 * len) {
            std::int64_t const zeta = t.zetas[static_cast<std::size_t>(i++)];
            for (int j = start; j < start + len; ++j) {
                std::int32_t const product = reduce(zeta * f[static_cast<std::size_t>(j + len)]);
                f[static_cast<std::size_t>(j + len)] = reduce(f[static_cast<std::size_t>(j)] - product);
                f[static_cast<std::size_t>(j)] = reduce(f[static_cast<std::size_t>(j)] + product);
            }
        }
    }
}

// Algorithm 10.
void inverse_ntt(Poly& f)
{
    Tables const& t = tables();
    int i = 127;
    for (int len = 2; len <= 128; len *= 2) {
        for (int start = 0; start < n; start += 2 * len) {
            std::int64_t const zeta = t.zetas[static_cast<std::size_t>(i--)];
            for (int j = start; j < start + len; ++j) {
                std::int32_t const low = f[static_cast<std::size_t>(j)];
                std::int32_t const high = f[static_cast<std::size_t>(j + len)];
                f[static_cast<std::size_t>(j)] = reduce(low + high);
                f[static_cast<std::size_t>(j + len)] = reduce(zeta * reduce(high - low));
            }
        }
    }
    for (std::int32_t& c : f)
        c = reduce(static_cast<std::int64_t>(c) * 3303); // 128^-1 mod q
}

// Algorithms 11 and 12: the product of two polynomials in the NTT domain.
Poly multiply_ntts(Poly const& f, Poly const& g)
{
    Tables const& t = tables();
    Poly h {};
    for (std::size_t i = 0; i < 128; ++i) {
        std::int64_t const a0 = f[2 * i];
        std::int64_t const a1 = f[2 * i + 1];
        std::int64_t const b0 = g[2 * i];
        std::int64_t const b1 = g[2 * i + 1];
        h[2 * i] = reduce(a0 * b0 + reduce(a1 * b1) * static_cast<std::int64_t>(t.gammas[i]));
        h[2 * i + 1] = reduce(a0 * b1 + a1 * b0);
    }
    return h;
}

Poly add(Poly const& a, Poly const& b)
{
    Poly out {};
    for (std::size_t i = 0; i < n; ++i)
        out[i] = reduce(a[i] + b[i]);
    return out;
}

Poly subtract(Poly const& a, Poly const& b)
{
    Poly out {};
    for (std::size_t i = 0; i < n; ++i)
        out[i] = reduce(a[i] - b[i]);
    return out;
}

// Algorithms 5 and 6, for d < 12, and d = 12 with the reduction mod q.
void byte_encode(Poly const& f, int d, std::uint8_t* out)
{
    std::size_t bit = 0;
    std::fill(out, out + 32 * d, std::uint8_t { 0 });
    for (std::size_t i = 0; i < n; ++i) {
        std::uint32_t const value = static_cast<std::uint32_t>(f[i]);
        for (int b = 0; b < d; ++b, ++bit) {
            if ((value >> b) & 1u)
                out[bit / 8] |= static_cast<std::uint8_t>(1u << (bit % 8));
        }
    }
}

Poly byte_decode(std::uint8_t const* in, int d)
{
    Poly f {};
    std::size_t bit = 0;
    for (std::size_t i = 0; i < n; ++i) {
        std::uint32_t value = 0;
        for (int b = 0; b < d; ++b, ++bit)
            value |= static_cast<std::uint32_t>((in[bit / 8] >> (bit % 8)) & 1u) << b;
        f[i] = d == 12 ? static_cast<std::int32_t>(value % q) : static_cast<std::int32_t>(value);
    }
    return f;
}

// §4.2.1: Compress_d and Decompress_d, rounded to nearest.
Poly compress(Poly const& f, int d)
{
    Poly out {};
    for (std::size_t i = 0; i < n; ++i) {
        std::uint64_t const scaled = (static_cast<std::uint64_t>(f[i]) << d) + q / 2;
        out[i] = static_cast<std::int32_t>((scaled / q) & ((1u << d) - 1));
    }
    return out;
}

Poly decompress(Poly const& f, int d)
{
    Poly out {};
    for (std::size_t i = 0; i < n; ++i)
        out[i] = static_cast<std::int32_t>((static_cast<std::uint64_t>(f[i]) * q + (1u << (d - 1))) >> d);
    return out;
}

// Algorithm 7: a polynomial in the NTT domain from SHAKE128(ρ ‖ j ‖ i).
Poly sample_ntt(std::span<std::uint8_t const, 32> rho, std::uint8_t j, std::uint8_t i)
{
    Shake128 xof;
    xof.absorb(rho);
    std::uint8_t const indexes[2] = { j, i };
    xof.absorb(indexes);
    Poly a {};
    std::size_t filled = 0;
    std::uint8_t c[3];
    while (filled < n) {
        xof.squeeze(c);
        std::int32_t const d1 = c[0] + 256 * (c[1] % 16);
        std::int32_t const d2 = c[1] / 16 + 16 * c[2];
        if (d1 < q)
            a[filled++] = d1;
        if (d2 < q && filled < n)
            a[filled++] = d2;
    }
    return a;
}

// Algorithm 8, from PRF_η(s, b) = SHAKE256(s ‖ b) of 64η bytes.
Poly sample_cbd(std::span<std::uint8_t const, 32> s, std::uint8_t b, int eta)
{
    Shake256 prf;
    prf.absorb(s);
    prf.absorb(std::span<std::uint8_t const>(&b, 1));
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(64 * eta));
    prf.squeeze(bytes);
    auto const bit = [&](std::size_t index) { return (bytes[index / 8] >> (index % 8)) & 1; };
    Poly f {};
    for (std::size_t i = 0; i < n; ++i) {
        int x = 0;
        int y = 0;
        for (int j = 0; j < eta; ++j) {
            x += bit(2 * i * static_cast<std::size_t>(eta) + static_cast<std::size_t>(j));
            y += bit(2 * i * static_cast<std::size_t>(eta) + static_cast<std::size_t>(eta + j));
        }
        f[i] = reduce(x - y);
    }
    return f;
}

Matrix expand_matrix(std::span<std::uint8_t const, 32> rho)
{
    Matrix a {};
    for (int i = 0; i < k; ++i)
        for (int j = 0; j < k; ++j)
            a[static_cast<std::size_t>(i)][static_cast<std::size_t>(j)]
                = sample_ntt(rho, static_cast<std::uint8_t>(j), static_cast<std::uint8_t>(i));
    return a;
}

struct PkeKeys {
    std::array<std::uint8_t, 384 * k + 32> ek {};
    std::array<std::uint8_t, 384 * k> dk {};
};

// Algorithm 13.
PkeKeys pke_keygen(std::span<std::uint8_t const, 32> d)
{
    std::array<std::uint8_t, 33> seed {};
    std::copy(d.begin(), d.end(), seed.begin());
    seed[32] = static_cast<std::uint8_t>(k);
    std::array<std::uint8_t, 64> const g = sha3_512(seed);
    std::span<std::uint8_t const, 32> const rho(g.data(), 32);
    std::span<std::uint8_t const, 32> const sigma(g.data() + 32, 32);
    Matrix const a = expand_matrix(rho);
    std::uint8_t counter = 0;
    Vec s {};
    Vec e {};
    for (Poly& p : s)
        p = sample_cbd(sigma, counter++, eta1);
    for (Poly& p : e)
        p = sample_cbd(sigma, counter++, eta1);
    for (Poly& p : s)
        ntt(p);
    for (Poly& p : e)
        ntt(p);
    PkeKeys keys;
    for (std::size_t i = 0; i < k; ++i) {
        Poly t = e[i];
        for (std::size_t j = 0; j < k; ++j)
            t = add(t, multiply_ntts(a[i][j], s[j]));
        byte_encode(t, 12, keys.ek.data() + 384 * i);
        byte_encode(s[i], 12, keys.dk.data() + 384 * i);
    }
    std::copy(rho.begin(), rho.end(), keys.ek.begin() + 384 * k);
    return keys;
}

// Algorithm 14.
MlKem768Ciphertext pke_encrypt(std::span<std::uint8_t const> ek, std::span<std::uint8_t const, 32> m,
    std::span<std::uint8_t const, 32> r)
{
    Vec t {};
    for (std::size_t i = 0; i < k; ++i)
        t[i] = byte_decode(ek.data() + 384 * i, 12);
    std::span<std::uint8_t const, 32> const rho(ek.data() + 384 * k, 32);
    Matrix const a = expand_matrix(rho);
    std::uint8_t counter = 0;
    Vec y {};
    Vec e1 {};
    for (Poly& p : y)
        p = sample_cbd(r, counter++, eta1);
    for (Poly& p : e1)
        p = sample_cbd(r, counter++, eta2);
    Poly const e2 = sample_cbd(r, counter, eta2);
    for (Poly& p : y)
        ntt(p);
    MlKem768Ciphertext c {};
    for (std::size_t i = 0; i < k; ++i) {
        Poly u {};
        for (std::size_t j = 0; j < k; ++j)
            u = add(u, multiply_ntts(a[j][i], y[j]));
        inverse_ntt(u);
        u = add(u, e1[i]);
        byte_encode(compress(u, du), du, c.data() + 32 * du * i);
    }
    Poly v {};
    for (std::size_t j = 0; j < k; ++j)
        v = add(v, multiply_ntts(t[j], y[j]));
    inverse_ntt(v);
    Poly const mu = decompress(byte_decode(m.data(), 1), 1);
    v = add(add(v, e2), mu);
    byte_encode(compress(v, dv), dv, c.data() + 32 * du * k);
    return c;
}

// Algorithm 15.
std::array<std::uint8_t, 32> pke_decrypt(std::span<std::uint8_t const> dk, std::span<std::uint8_t const> c)
{
    Vec u {};
    for (std::size_t i = 0; i < k; ++i) {
        u[i] = decompress(byte_decode(c.data() + 32 * du * i, du), du);
        ntt(u[i]);
    }
    Poly const v = decompress(byte_decode(c.data() + 32 * du * k, dv), dv);
    Poly product {};
    for (std::size_t i = 0; i < k; ++i)
        product = add(product, multiply_ntts(byte_decode(dk.data() + 384 * i, 12), u[i]));
    inverse_ntt(product);
    Poly const w = subtract(v, product);
    std::array<std::uint8_t, 32> m {};
    byte_encode(compress(w, 1), 1, m.data());
    return m;
}

} // namespace

MlKem768KeyPair mlkem768_keygen(std::span<std::uint8_t const, 32> d, std::span<std::uint8_t const, 32> z)
{
    PkeKeys const pke = pke_keygen(d);
    MlKem768KeyPair pair;
    std::copy(pke.ek.begin(), pke.ek.end(), pair.encapsulation_key.begin());
    auto out = pair.decapsulation_key.begin();
    out = std::copy(pke.dk.begin(), pke.dk.end(), out);
    out = std::copy(pke.ek.begin(), pke.ek.end(), out);
    std::array<std::uint8_t, 32> const h = sha3_256(pke.ek);
    out = std::copy(h.begin(), h.end(), out);
    std::copy(z.begin(), z.end(), out);
    return pair;
}

std::optional<MlKem768Encapsulation> mlkem768_encapsulate(std::span<std::uint8_t const> ek,
    std::span<std::uint8_t const, 32> m)
{
    if (ek.size() != mlkem768_encapsulation_key_size)
        return std::nullopt;
    // §7.2: the encoded coefficients are each below q.
    for (std::size_t i = 0; i < k; ++i) {
        Poly const t = byte_decode(ek.data() + 384 * i, 12);
        std::array<std::uint8_t, 384> again {};
        byte_encode(t, 12, again.data());
        if (!std::equal(again.begin(), again.end(), ek.begin() + static_cast<std::ptrdiff_t>(384 * i)))
            return std::nullopt;
    }
    std::array<std::uint8_t, 64> input {};
    std::copy(m.begin(), m.end(), input.begin());
    std::array<std::uint8_t, 32> const h = sha3_256(ek);
    std::copy(h.begin(), h.end(), input.begin() + 32);
    std::array<std::uint8_t, 64> const g = sha3_512(input);
    MlKem768Encapsulation result;
    std::copy(g.begin(), g.begin() + 32, result.shared_secret.begin());
    result.ciphertext = pke_encrypt(ek, m, std::span<std::uint8_t const, 32>(g.data() + 32, 32));
    return result;
}

std::optional<MlKemSharedSecret> mlkem768_decapsulate(std::span<std::uint8_t const> dk, std::span<std::uint8_t const> c)
{
    if (dk.size() != mlkem768_decapsulation_key_size || c.size() != mlkem768_ciphertext_size)
        return std::nullopt;
    std::span<std::uint8_t const> const dk_pke = dk.subspan(0, 384 * k);
    std::span<std::uint8_t const> const ek = dk.subspan(384 * k, 384 * k + 32);
    std::span<std::uint8_t const> const h = dk.subspan(768 * k + 32, 32);
    std::span<std::uint8_t const> const z = dk.subspan(768 * k + 64, 32);
    std::array<std::uint8_t, 32> const m = pke_decrypt(dk_pke, c);
    std::array<std::uint8_t, 64> input {};
    std::copy(m.begin(), m.end(), input.begin());
    std::copy(h.begin(), h.end(), input.begin() + 32);
    std::array<std::uint8_t, 64> const g = sha3_512(input);
    // The implicit rejection value J(z ‖ c).
    Shake256 j;
    j.absorb(z);
    j.absorb(c);
    MlKemSharedSecret rejection {};
    j.squeeze(rejection);
    MlKem768Ciphertext const again = pke_encrypt(ek, m, std::span<std::uint8_t const, 32>(g.data() + 32, 32));
    // Constant time: every byte compared, the choice made by a mask.
    std::uint8_t difference = 0;
    for (std::size_t i = 0; i < mlkem768_ciphertext_size; ++i)
        difference |= static_cast<std::uint8_t>(again[i] ^ c[i]);
    std::uint8_t const keep = static_cast<std::uint8_t>(((static_cast<unsigned>(difference) - 1u) >> 8) & 0xff);
    MlKemSharedSecret secret {};
    for (std::size_t i = 0; i < mlkem_shared_secret_size; ++i)
        secret[i] = static_cast<std::uint8_t>((g[i] & keep) | (rejection[i] & static_cast<std::uint8_t>(~keep)));
    return secret;
}

} // namespace sashfold::crypto
