#pragma once

// The inverse MDCT of a power-of-two size, fast: N/2 coefficients to N
// samples, y[n] = scale · Σk X[k] cos(2π/N (n + 1/2 + N/4)(k + 1/2)),
// through a DCT-IV of N/2 points done as a complex FFT of N/4 (a pre- and a
// post-twiddle around it), and the DCT-IV's output unfolded into the three
// parts of the MDCT's by its symmetry. O(N log N), where the direct sum is
// O(N²): a 4096-sample Vorbis block costs some 50 thousand operations, not
// four million. Checked against the direct sum (tests/test_vorbis.cpp).

#include <complex>
#include <vector>

namespace sashfold::media {

class FastImdct {
public:
    FastImdct(int n, float scale);
    int size() const { return m_n; }
    // `in` holds N/2 coefficients, `out` takes N samples.
    void run(float const* in, float* out) const;

private:
    int m_n;
    float m_scale;
    std::vector<std::complex<float>> m_pre; // exp(-iπ(4n+1)/(4M)), M = N/2
    std::vector<std::complex<float>> m_post; // exp(-iπk/M)
    std::vector<std::complex<float>> m_twiddle; // the FFT's, of N/4 points
    std::vector<int> m_reverse; // bit-reversed order of N/4
    mutable std::vector<std::complex<float>> m_work;
    mutable std::vector<float> m_dct;
};

}
