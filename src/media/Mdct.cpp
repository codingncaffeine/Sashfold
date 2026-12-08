#include "media/Mdct.h"

#include <cmath>
#include <numbers>

namespace sashfold::media {

FastImdct::FastImdct(int n, float scale)
    : m_n(n)
    , m_scale(scale)
{
    int const m = n / 2; // the DCT-IV's points
    int const h = m / 2; // the FFT's
    double const pi = std::numbers::pi;
    m_pre.resize(static_cast<std::size_t>(h));
    m_post.resize(static_cast<std::size_t>(h));
    for (int i = 0; i < h; ++i) {
        m_pre[static_cast<std::size_t>(i)] = std::polar(1.0f, static_cast<float>(-pi * (4 * i + 1) / (4.0 * m)));
        m_post[static_cast<std::size_t>(i)] = std::polar(1.0f, static_cast<float>(-pi * i / m));
    }
    m_twiddle.resize(static_cast<std::size_t>(h / 2 > 0 ? h / 2 : 1));
    for (int i = 0; i < h / 2; ++i)
        m_twiddle[static_cast<std::size_t>(i)] = std::polar(1.0f, static_cast<float>(-2 * pi * i / h));
    int bits = 0;
    while ((1 << bits) < h)
        ++bits;
    m_reverse.resize(static_cast<std::size_t>(h));
    for (int i = 0; i < h; ++i) {
        int r = 0;
        for (int b = 0; b < bits; ++b)
            r |= ((i >> b) & 1) << (bits - 1 - b);
        m_reverse[static_cast<std::size_t>(i)] = r;
    }
    m_work.resize(static_cast<std::size_t>(h));
    m_dct.resize(static_cast<std::size_t>(m));
}

void FastImdct::run(float const* in, float* out) const
{
    int const m = m_n / 2;
    int const h = m / 2;
    // The DCT-IV of the coefficients: pairs folded into complex values and
    // turned, a forward FFT, turned again.
    for (int i = 0; i < h; ++i) {
        std::complex<float> const v(in[2 * i], in[m - 1 - 2 * i]);
        m_work[static_cast<std::size_t>(m_reverse[static_cast<std::size_t>(i)])] = v * m_pre[static_cast<std::size_t>(i)];
    }
    for (int span = 1; span < h; span *= 2) {
        int const stride = h / (2 * span);
        for (int start = 0; start < h; start += 2 * span) {
            for (int k = 0; k < span; ++k) {
                std::complex<float>& a = m_work[static_cast<std::size_t>(start + k)];
                std::complex<float>& b = m_work[static_cast<std::size_t>(start + k + span)];
                std::complex<float> const t = b * m_twiddle[static_cast<std::size_t>(k * stride)];
                b = a - t;
                a += t;
            }
        }
    }
    for (int k = 0; k < h; ++k) {
        std::complex<float> const y = m_work[static_cast<std::size_t>(k)] * m_post[static_cast<std::size_t>(k)];
        m_dct[static_cast<std::size_t>(2 * k)] = y.real() * m_scale;
        m_dct[static_cast<std::size_t>(m - 1 - 2 * k)] = -y.imag() * m_scale;
    }
    // The MDCT's three parts: the DCT-IV forwards, backwards, and negated.
    int const q = m / 2;
    for (int i = 0; i < q; ++i)
        out[i] = m_dct[static_cast<std::size_t>(i + q)];
    for (int i = q; i < 3 * q; ++i)
        out[i] = -m_dct[static_cast<std::size_t>(3 * q - 1 - i)];
    for (int i = 3 * q; i < 4 * q; ++i)
        out[i] = -m_dct[static_cast<std::size_t>(i - 3 * q)];
}

}
