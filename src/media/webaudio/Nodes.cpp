// The Web Audio nodes beyond the first few (Graph.h): splitter and merger,
// delay, the panners, the filters, the wave shaper, the compressor, the
// convolver and the script processor, each as the specification's section
// for it gives its arithmetic.

#include "media/webaudio/Graph.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace sashfold::media::webaudio {

namespace {

constexpr double pi = std::numbers::pi;

void silence(Bus& bus, int channels)
{
    bus.resize(static_cast<std::size_t>(std::max(channels, 1)));
    for (auto& ch : bus)
        ch.fill(0.0f);
}

float limit() { return std::numeric_limits<float>::max(); }

// An in-place radix-2 FFT; `inverse` without the 1/N.
void fft(std::vector<std::complex<float>>& x, bool inverse)
{
    std::size_t const n = x.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j)
            std::swap(x[i], x[j]);
    }
    for (std::size_t len = 2; len <= n; len <<= 1) {
        double const angle = (inverse ? 2 : -2) * pi / static_cast<double>(len);
        std::complex<float> const w(static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle)));
        for (std::size_t i = 0; i < n; i += len) {
            std::complex<float> wk = 1;
            for (std::size_t k = 0; k < len / 2; ++k) {
                std::complex<float> const u = x[i + k];
                std::complex<float> const v = x[i + k + len / 2] * wk;
                x[i + k] = u + v;
                x[i + k + len / 2] = u - v;
                wk *= w;
            }
        }
    }
}

} // namespace

// --- Splitter and merger (§1.11, §1.12) -------------------------------------------------

ChannelSplitterNode::ChannelSplitterNode(Graph& graph, int outputs)
    : Node(graph, 1, outputs)
{
    channel_count = outputs;
    count_mode = CountMode::Explicit;
    interpretation = Interpretation::Discrete;
}

void ChannelSplitterNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t)
{
    for (std::size_t o = 0; o < outputs.size(); ++o) {
        silence(outputs[o], 1);
        if (o < inputs[0].size())
            outputs[o][0] = inputs[0][o];
    }
}

ChannelMergerNode::ChannelMergerNode(Graph& graph, int inputs)
    : Node(graph, inputs, 1)
{
    channel_count = 1;
    count_mode = CountMode::Explicit;
}

void ChannelMergerNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t)
{
    silence(outputs[0], static_cast<int>(inputs.size()));
    for (std::size_t i = 0; i < inputs.size(); ++i)
        outputs[0][i] = inputs[i][0];
}

// --- Delay (§1.18) ----------------------------------------------------------------------

DelayNode::DelayNode(Graph& graph, double max)
    : Node(graph, 1, 1)
    , delay_time(graph, 0.0f, 0.0f, static_cast<float>(max), true)
    , max_delay(max)
{
}

void DelayNode::produce(std::vector<Bus>& outputs, std::int64_t frame)
{
    int const channels = m_ring.empty() ? 1 : static_cast<int>(m_ring.size());
    silence(outputs[0], channels);
    if (m_ring.empty())
        return;
    std::array<float, quantum> d {};
    delay_time.render(frame, d.data());
    double const rate = graph().sample_rate();
    std::size_t const size = m_ring[0].size();
    for (int i = 0; i < quantum; ++i) {
        // The frame `delay` before this one, between two held frames.
        double const back = std::clamp(static_cast<double>(d[static_cast<std::size_t>(i)]) * rate, 0.0, static_cast<double>(size - quantum - 1));
        double const at = static_cast<double>(frame + i) - back;
        if (at < 0)
            continue;
        auto const k = static_cast<std::int64_t>(std::floor(at));
        double const frac = at - static_cast<double>(k);
        for (int c = 0; c < channels; ++c) {
            auto const& ring = m_ring[static_cast<std::size_t>(c)];
            double const a = static_cast<double>(ring[static_cast<std::size_t>(k) % size]);
            double const b = static_cast<double>(ring[static_cast<std::size_t>(k + 1) % size]);
            // A frame not written yet (a delay shorter than a quantum in a
            // cycle) is the one written longest ago: as the specification
            // clamps such a delay to a quantum, close enough.
            outputs[0][static_cast<std::size_t>(c)][static_cast<std::size_t>(i)] = static_cast<float>(a + (b - a) * frac);
        }
    }
}

void DelayNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame)
{
    (void)outputs;
    std::size_t const size = static_cast<std::size_t>(std::ceil(max_delay * graph().sample_rate())) + 2 * quantum + 2;
    if (m_ring.size() != inputs[0].size()) {
        std::vector<std::vector<float>> grown(inputs[0].size(), std::vector<float>(size, 0.0f));
        for (std::size_t c = 0; c < std::min(grown.size(), m_ring.size()); ++c)
            grown[c] = m_ring[c];
        m_ring = std::move(grown);
    }
    for (std::size_t c = 0; c < m_ring.size(); ++c)
        for (int i = 0; i < quantum; ++i)
            m_ring[c][static_cast<std::size_t>(frame + i) % size] = inputs[0][c][static_cast<std::size_t>(i)];
    m_written = frame + quantum;
}

// --- The panners (§1.23, §1.31) ---------------------------------------------------------

StereoPannerNode::StereoPannerNode(Graph& graph)
    : Node(graph, 1, 1)
    , pan(graph, 0.0f, -1.0f, 1.0f, true)
{
    channel_count = 2;
    count_mode = CountMode::ClampedMax;
}

namespace {

// Equal-power panning of a mono or stereo input to stereo (§1.31.3), by a
// position from -1 (left) to 1 (right).
void equal_power(Bus const& in, Bus& out, int i, double position)
{
    if (in.size() == 1) {
        double const x = (position + 1) / 2;
        float const s = in[0][static_cast<std::size_t>(i)];
        out[0][static_cast<std::size_t>(i)] = static_cast<float>(static_cast<double>(s) * std::cos(x * pi / 2));
        out[1][static_cast<std::size_t>(i)] = static_cast<float>(static_cast<double>(s) * std::sin(x * pi / 2));
        return;
    }
    double const l = static_cast<double>(in[0][static_cast<std::size_t>(i)]);
    double const r = static_cast<double>(in[1][static_cast<std::size_t>(i)]);
    if (position <= 0) {
        double const x = position + 1;
        out[0][static_cast<std::size_t>(i)] = static_cast<float>(l + r * std::cos(x * pi / 2));
        out[1][static_cast<std::size_t>(i)] = static_cast<float>(r * std::sin(x * pi / 2));
    } else {
        double const x = position;
        out[0][static_cast<std::size_t>(i)] = static_cast<float>(l * std::cos(x * pi / 2));
        out[1][static_cast<std::size_t>(i)] = static_cast<float>(r + l * std::sin(x * pi / 2));
    }
}

} // namespace

void StereoPannerNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame)
{
    silence(outputs[0], 2);
    std::array<float, quantum> p {};
    pan.render(frame, p.data());
    for (int i = 0; i < quantum; ++i)
        equal_power(inputs[0], outputs[0], i, std::clamp(static_cast<double>(p[static_cast<std::size_t>(i)]), -1.0, 1.0));
}

Listener::Listener(Graph& graph)
    : position_x(graph, 0, -limit(), limit(), true)
    , position_y(graph, 0, -limit(), limit(), true)
    , position_z(graph, 0, -limit(), limit(), true)
    , forward_x(graph, 0, -limit(), limit(), true)
    , forward_y(graph, 0, -limit(), limit(), true)
    , forward_z(graph, -1, -limit(), limit(), true)
    , up_x(graph, 0, -limit(), limit(), true)
    , up_y(graph, 1, -limit(), limit(), true)
    , up_z(graph, 0, -limit(), limit(), true)
{
}

PannerNode::PannerNode(Graph& graph, Listener& listener)
    : Node(graph, 1, 1)
    , position_x(graph, 0, -limit(), limit(), true)
    , position_y(graph, 0, -limit(), limit(), true)
    , position_z(graph, 0, -limit(), limit(), true)
    , orientation_x(graph, 1, -limit(), limit(), true)
    , orientation_y(graph, 0, -limit(), limit(), true)
    , orientation_z(graph, 0, -limit(), limit(), true)
    , m_listener(listener)
{
    channel_count = 2;
    count_mode = CountMode::ClampedMax;
}

namespace {

struct Vec {
    double x = 0, y = 0, z = 0;
    Vec operator-(Vec const& o) const { return { x - o.x, y - o.y, z - o.z }; }
    Vec operator*(double k) const { return { x * k, y * k, z * k }; }
    double dot(Vec const& o) const { return x * o.x + y * o.y + z * o.z; }
    Vec cross(Vec const& o) const { return { y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x }; }
    double length() const { return std::sqrt(dot(*this)); }
    Vec normalized() const
    {
        double const l = length();
        return l > 0 ? Vec { x / l, y / l, z / l } : Vec {};
    }
};

} // namespace

void PannerNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame)
{
    silence(outputs[0], 2);
    // The positions as of this quantum's first frame (k-rate here; the
    // specification's a-rate panning is owed).
    auto first = [frame](Param& p) {
        std::array<float, quantum> v {};
        p.render(frame, v.data());
        return static_cast<double>(v[0]);
    };
    Vec const source { first(position_x), first(position_y), first(position_z) };
    Vec const orientation { first(orientation_x), first(orientation_y), first(orientation_z) };
    Vec const listener { first(m_listener.position_x), first(m_listener.position_y), first(m_listener.position_z) };
    Vec const forward { first(m_listener.forward_x), first(m_listener.forward_y), first(m_listener.forward_z) };
    Vec const up_given { first(m_listener.up_x), first(m_listener.up_y), first(m_listener.up_z) };
    // Azimuth (§1.23.5, "Azimuth and Elevation").
    double azimuth = 0;
    Vec const to_source = (source - listener).normalized();
    if (to_source.length() > 0) {
        Vec const forward_n = forward.normalized();
        Vec const right = forward_n.cross(up_given).normalized();
        Vec const up = right.cross(forward_n);
        Vec const projected = (to_source - up * to_source.dot(up)).normalized();
        azimuth = 180 / pi * std::acos(std::clamp(projected.dot(right), -1.0, 1.0));
        if (projected.dot(forward_n) < 0)
            azimuth = 360 - azimuth;
        azimuth = azimuth >= 0 && azimuth <= 270 ? 90 - azimuth : 450 - azimuth;
    }
    if (azimuth > 90)
        azimuth = 180 - azimuth;
    else if (azimuth < -90)
        azimuth = -180 - azimuth;
    // Distance (§1.23.6) and cone (§1.23.7) gains.
    double const distance = (source - listener).length();
    double gain = 1;
    double const ref = ref_distance;
    if (distance_model == "linear") {
        double const d = std::clamp(distance, ref, std::max(ref, max_distance));
        gain = max_distance > ref ? 1 - std::clamp(rolloff_factor, 0.0, 1.0) * (d - ref) / (max_distance - ref) : 1;
    } else if (distance_model == "exponential") {
        gain = ref > 0 ? std::pow(std::max(distance, ref) / ref, -rolloff_factor) : 0;
    } else {
        gain = ref > 0 || rolloff_factor > 0 ? ref / (ref + rolloff_factor * (std::max(distance, ref) - ref)) : 1;
    }
    if (orientation.length() > 0 && !(cone_inner_angle == 360 && cone_outer_angle == 360)) {
        Vec const to_listener = (listener - source).normalized();
        double const angle = 180 / pi * std::acos(std::clamp(to_listener.dot(orientation.normalized()), -1.0, 1.0));
        double const inner = std::abs(cone_inner_angle) / 2;
        double const outer = std::abs(cone_outer_angle) / 2;
        if (angle > outer)
            gain *= cone_outer_gain;
        else if (angle > inner && outer > inner)
            gain *= 1 + (cone_outer_gain - 1) * (angle - inner) / (outer - inner);
    }
    if (!std::isfinite(gain))
        gain = 0;
    // HRTF is played as equal power (the measured responses are owed).
    double const position = azimuth / 90;
    for (int i = 0; i < quantum; ++i) {
        equal_power(inputs[0], outputs[0], i, inputs[0].size() == 1 ? position : (azimuth <= 0 ? (azimuth + 90) / 90 - 1 : azimuth / 90));
        outputs[0][0][static_cast<std::size_t>(i)] *= static_cast<float>(gain);
        outputs[0][1][static_cast<std::size_t>(i)] *= static_cast<float>(gain);
    }
}

// --- The filters (§1.13, §1.21) ---------------------------------------------------------

BiquadFilterNode::BiquadFilterNode(Graph& graph)
    : Node(graph, 1, 1)
    , frequency(graph, 350, 0, static_cast<float>(graph.sample_rate() / 2), true)
    , detune(graph, 0, -153600, 153600, true)
    , q(graph, 1, -limit(), limit(), true)
    , gain(graph, 0, -limit(), 1541, true)
{
}

// The Audio EQ Cookbook's coefficients as §1.13.5 gives them, a0 divided out.
std::array<double, 6> BiquadFilterNode::coefficients(double f0, double d, double q_value, double g) const
{
    double const rate = const_cast<BiquadFilterNode*>(this)->graph().sample_rate();
    double const nyquist = rate / 2;
    double const f = std::clamp(f0 * std::exp2(d / 1200), 0.0, nyquist);
    double const w0 = 2 * pi * f / rate;
    double const cw = std::cos(w0), sw = std::sin(w0);
    double const a_gain = std::pow(10.0, g / 40);
    double const alpha_q = sw / (2 * q_value);
    double const alpha_qdb = sw / (2 * std::pow(10.0, q_value / 20));
    double const alpha_s = sw / 2 * std::sqrt(2.0);
    double b0 = 1, b1 = 0, b2 = 0, a0 = 1, a1 = 0, a2 = 0;
    if (type == "lowpass") {
        b0 = (1 - cw) / 2, b1 = 1 - cw, b2 = (1 - cw) / 2, a0 = 1 + alpha_qdb, a1 = -2 * cw, a2 = 1 - alpha_qdb;
    } else if (type == "highpass") {
        b0 = (1 + cw) / 2, b1 = -(1 + cw), b2 = (1 + cw) / 2, a0 = 1 + alpha_qdb, a1 = -2 * cw, a2 = 1 - alpha_qdb;
    } else if (type == "bandpass") {
        b0 = alpha_q, b1 = 0, b2 = -alpha_q, a0 = 1 + alpha_q, a1 = -2 * cw, a2 = 1 - alpha_q;
    } else if (type == "notch") {
        b0 = 1, b1 = -2 * cw, b2 = 1, a0 = 1 + alpha_q, a1 = -2 * cw, a2 = 1 - alpha_q;
    } else if (type == "allpass") {
        b0 = 1 - alpha_q, b1 = -2 * cw, b2 = 1 + alpha_q, a0 = 1 + alpha_q, a1 = -2 * cw, a2 = 1 - alpha_q;
    } else if (type == "peaking") {
        b0 = 1 + alpha_q * a_gain, b1 = -2 * cw, b2 = 1 - alpha_q * a_gain, a0 = 1 + alpha_q / a_gain, a1 = -2 * cw, a2 = 1 - alpha_q / a_gain;
    } else if (type == "lowshelf") {
        double const r = 2 * alpha_s * std::sqrt(a_gain);
        b0 = a_gain * ((a_gain + 1) - (a_gain - 1) * cw + r);
        b1 = 2 * a_gain * ((a_gain - 1) - (a_gain + 1) * cw);
        b2 = a_gain * ((a_gain + 1) - (a_gain - 1) * cw - r);
        a0 = (a_gain + 1) + (a_gain - 1) * cw + r;
        a1 = -2 * ((a_gain - 1) + (a_gain + 1) * cw);
        a2 = (a_gain + 1) + (a_gain - 1) * cw - r;
    } else if (type == "highshelf") {
        double const r = 2 * alpha_s * std::sqrt(a_gain);
        b0 = a_gain * ((a_gain + 1) + (a_gain - 1) * cw + r);
        b1 = -2 * a_gain * ((a_gain - 1) + (a_gain + 1) * cw);
        b2 = a_gain * ((a_gain + 1) + (a_gain - 1) * cw - r);
        a0 = (a_gain + 1) - (a_gain - 1) * cw + r;
        a1 = 2 * ((a_gain - 1) - (a_gain + 1) * cw);
        a2 = (a_gain + 1) - (a_gain - 1) * cw - r;
    }
    if (a0 == 0 || !std::isfinite(a0))
        return { 1, 0, 0, 0, 0, 0 };
    return { b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0, 0 };
}

void BiquadFilterNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame)
{
    Bus const& in = inputs[0];
    outputs[0] = in;
    if (m_state.size() != in.size())
        m_state.assign(in.size(), { 0, 0, 0, 0 });
    std::array<float, quantum> f {}, d {}, qv {}, g {};
    frequency.render(frame, f.data());
    detune.render(frame, d.data());
    q.render(frame, qv.data());
    gain.render(frame, g.data());
    bool const steady = std::all_of(f.begin(), f.end(), [&](float v) { return v == f[0]; }) && std::all_of(d.begin(), d.end(), [&](float v) { return v == d[0]; })
        && std::all_of(qv.begin(), qv.end(), [&](float v) { return v == qv[0]; }) && std::all_of(g.begin(), g.end(), [&](float v) { return v == g[0]; });
    std::array<double, 6> c = coefficients(static_cast<double>(f[0]), static_cast<double>(d[0]), static_cast<double>(qv[0]), static_cast<double>(g[0]));
    for (int i = 0; i < quantum; ++i) {
        if (!steady && i > 0)
            c = coefficients(static_cast<double>(f[static_cast<std::size_t>(i)]), static_cast<double>(d[static_cast<std::size_t>(i)]), static_cast<double>(qv[static_cast<std::size_t>(i)]), static_cast<double>(g[static_cast<std::size_t>(i)]));
        for (std::size_t ch = 0; ch < in.size(); ++ch) {
            auto& s = m_state[ch];
            double const x = static_cast<double>(in[ch][static_cast<std::size_t>(i)]);
            double y = c[0] * x + c[1] * s[0] + c[2] * s[1] - c[3] * s[2] - c[4] * s[3];
            if (!std::isfinite(y))
                y = 0;
            s[1] = s[0];
            s[0] = x;
            s[3] = s[2];
            s[2] = y;
            outputs[0][ch][static_cast<std::size_t>(i)] = static_cast<float>(y);
        }
    }
}

void BiquadFilterNode::frequency_response(std::vector<float> const& hz, std::vector<float>& magnitude, std::vector<float>& phase)
{
    std::array<float, quantum> f {}, d {}, qv {}, g {};
    std::int64_t const frame = graph().frame();
    frequency.render(frame, f.data());
    detune.render(frame, d.data());
    q.render(frame, qv.data());
    gain.render(frame, g.data());
    std::array<double, 6> const c = coefficients(static_cast<double>(f[0]), static_cast<double>(d[0]), static_cast<double>(qv[0]), static_cast<double>(g[0]));
    double const nyquist = graph().sample_rate() / 2;
    magnitude.assign(hz.size(), 0);
    phase.assign(hz.size(), 0);
    for (std::size_t k = 0; k < hz.size(); ++k) {
        double const v = static_cast<double>(hz[k]);
        if (!(v >= 0 && v <= nyquist)) {
            magnitude[k] = phase[k] = std::numeric_limits<float>::quiet_NaN();
            continue;
        }
        std::complex<double> const z = std::polar(1.0, -pi * v / nyquist);
        std::complex<double> const num = c[0] + c[1] * z + c[2] * z * z;
        std::complex<double> const den = 1.0 + c[3] * z + c[4] * z * z;
        std::complex<double> const h = num / den;
        magnitude[k] = static_cast<float>(std::abs(h));
        phase[k] = static_cast<float>(std::arg(h));
    }
}

IIRFilterNode::IIRFilterNode(Graph& graph, std::vector<double> feedforward, std::vector<double> feedback)
    : Node(graph, 1, 1)
{
    double const a0 = feedback.empty() ? 1 : feedback[0];
    for (double& v : feedforward)
        v /= a0;
    for (double& v : feedback)
        v /= a0;
    m_b = std::move(feedforward);
    m_a = std::move(feedback);
}

void IIRFilterNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t)
{
    Bus const& in = inputs[0];
    outputs[0] = in;
    if (m_x.size() != in.size()) {
        m_x.assign(in.size(), std::vector<double>(m_b.size(), 0.0));
        m_y.assign(in.size(), std::vector<double>(m_a.size(), 0.0));
    }
    for (std::size_t ch = 0; ch < in.size(); ++ch) {
        auto& xs = m_x[ch];
        auto& ys = m_y[ch];
        for (int i = 0; i < quantum; ++i) {
            // Histories newest first.
            std::rotate(xs.rbegin(), xs.rbegin() + 1, xs.rend());
            xs[0] = static_cast<double>(in[ch][static_cast<std::size_t>(i)]);
            double y = 0;
            for (std::size_t k = 0; k < m_b.size(); ++k)
                y += m_b[k] * xs[k];
            for (std::size_t k = 1; k < m_a.size(); ++k)
                y -= m_a[k] * ys[k - 1];
            if (!std::isfinite(y))
                y = 0;
            if (!ys.empty()) {
                std::rotate(ys.rbegin(), ys.rbegin() + 1, ys.rend());
                ys[0] = y;
            }
            outputs[0][ch][static_cast<std::size_t>(i)] = static_cast<float>(y);
        }
    }
}

void IIRFilterNode::frequency_response(std::vector<float> const& hz, std::vector<float>& magnitude, std::vector<float>& phase) const
{
    double const nyquist = const_cast<IIRFilterNode*>(this)->graph().sample_rate() / 2;
    magnitude.assign(hz.size(), 0);
    phase.assign(hz.size(), 0);
    for (std::size_t k = 0; k < hz.size(); ++k) {
        double const v = static_cast<double>(hz[k]);
        if (!(v >= 0 && v <= nyquist)) {
            magnitude[k] = phase[k] = std::numeric_limits<float>::quiet_NaN();
            continue;
        }
        std::complex<double> const z = std::polar(1.0, -pi * v / nyquist);
        std::complex<double> num = 0, den = 0, zk = 1;
        for (std::size_t i = 0; i < std::max(m_b.size(), m_a.size()); ++i) {
            if (i < m_b.size())
                num += m_b[i] * zk;
            if (i < m_a.size())
                den += m_a[i] * zk;
            zk *= z;
        }
        std::complex<double> const h = num / den;
        magnitude[k] = static_cast<float>(std::abs(h));
        phase[k] = static_cast<float>(std::arg(h));
    }
}

// --- The wave shaper (§1.33) ------------------------------------------------------------

WaveShaperNode::WaveShaperNode(Graph& graph)
    : Node(graph, 1, 1)
{
}

void WaveShaperNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t)
{
    outputs[0] = inputs[0];
    if (curve.empty())
        return;
    std::size_t const n = curve.size();
    auto shape = [&](double x) -> double {
        // §1.33.3: v = (N-1)/2 · (x + 1), read between the curve's points,
        // its ends held beyond.
        double const v = static_cast<double>(n - 1) / 2 * (x + 1);
        if (v <= 0)
            return static_cast<double>(curve.front());
        if (v >= static_cast<double>(n - 1))
            return static_cast<double>(curve.back());
        auto const k = static_cast<std::size_t>(v);
        double const f = v - static_cast<double>(k);
        double const a = static_cast<double>(curve[k]), b = static_cast<double>(curve[k + 1]);
        return a + (b - a) * f;
    };
    for (auto& ch : outputs[0]) {
        if (oversample <= 1) {
            for (float& s : ch)
                s = static_cast<float>(shape(static_cast<double>(s)));
            continue;
        }
        // Oversampled: the signal read between its frames, shaped there,
        // and averaged back (a plain interpolation and box filter: the
        // shipping engines' polyphase filters are owed).
        std::array<float, quantum> original = ch;
        for (int i = 0; i < quantum; ++i) {
            double sum = 0;
            double const a = static_cast<double>(original[static_cast<std::size_t>(i)]);
            double const b = i + 1 < quantum ? static_cast<double>(original[static_cast<std::size_t>(i + 1)]) : a;
            for (int k = 0; k < oversample; ++k)
                sum += shape(a + (b - a) * k / oversample);
            ch[static_cast<std::size_t>(i)] = static_cast<float>(sum / oversample);
        }
    }
}

// --- The compressor (§1.19) ---------------------------------------------------------------

DynamicsCompressorNode::DynamicsCompressorNode(Graph& graph)
    : Node(graph, 1, 1)
    , threshold(graph, -24, -100, 0, false)
    , knee(graph, 30, 0, 40, false)
    , ratio(graph, 12, 1, 20, false)
    , attack(graph, 0.003f, 0, 1, false)
    , release(graph, 0.25f, 0, 1, false)
{
    channel_count = 2;
    count_mode = CountMode::ClampedMax;
}

void DynamicsCompressorNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame)
{
    outputs[0] = inputs[0];
    std::array<float, quantum> v {};
    threshold.render(frame, v.data());
    double const t = static_cast<double>(v[0]);
    knee.render(frame, v.data());
    double const k = static_cast<double>(v[0]);
    ratio.render(frame, v.data());
    double const r = static_cast<double>(v[0]);
    attack.render(frame, v.data());
    double const at = static_cast<double>(v[0]);
    release.render(frame, v.data());
    double const rel = static_cast<double>(v[0]);
    double const rate = graph().sample_rate();
    // The static curve in dB, its knee a quadratic, and the gain that
    // brings a full-scale signal back up (§1.19.4's makeup gain).
    auto curve = [&](double x) {
        if (x < t - k / 2)
            return x;
        if (x > t + k / 2 || k <= 0)
            return t + (x - t) / r;
        double const over = x - t + k / 2;
        return x + (1 / r - 1) * over * over / (2 * k);
    };
    double const makeup = std::pow(1 / std::pow(10.0, curve(0) / 20), 0.6);
    double const attack_k = std::exp(-1 / (std::max(at, 1e-4) * rate));
    double const release_k = std::exp(-1 / (std::max(rel, 1e-4) * rate));
    Bus& out = outputs[0];
    for (int i = 0; i < quantum; ++i) {
        double peak = 0;
        for (auto const& ch : out)
            peak = std::max(peak, static_cast<double>(std::abs(ch[static_cast<std::size_t>(i)])));
        double const level = peak > 1e-9 ? 20 * std::log10(peak) : -200;
        double const target = curve(level) - level; // dB, zero or below
        double const coefficient = target < m_envelope ? attack_k : release_k;
        m_envelope = target + (m_envelope - target) * coefficient;
        double const gain = std::pow(10.0, m_envelope / 20) * makeup;
        for (auto& ch : out)
            ch[static_cast<std::size_t>(i)] = static_cast<float>(static_cast<double>(ch[static_cast<std::size_t>(i)]) * gain);
    }
    reduction = static_cast<float>(m_envelope);
}

// --- The convolver (§1.16) ------------------------------------------------------------------

ConvolverNode::ConvolverNode(Graph& graph)
    : Node(graph, 1, 1)
{
    channel_count = 2;
    count_mode = CountMode::ClampedMax;
}

void ConvolverNode::set_buffer(std::shared_ptr<AudioData const> buffer, bool normalize)
{
    m_partitions.clear();
    m_history.clear();
    m_previous_input.clear();
    m_response_channels = 0;
    if (!buffer || buffer->channels.empty() || buffer->length() == 0)
        return;
    double scale = 1;
    if (normalize) {
        // §1.16.1 "calculateNormalizationScale".
        double power = 0;
        for (auto const& ch : buffer->channels)
            for (float s : ch)
                power += static_cast<double>(s) * static_cast<double>(s);
        power = std::sqrt(power / static_cast<double>(buffer->channels.size() * buffer->length()));
        if (!std::isfinite(power) || power < 0.000125)
            power = 0.000125;
        scale = 1 / power * 0.00125 * 44100 / static_cast<double>(buffer->sample_rate);
        if (buffer->channels.size() == 4)
            scale *= 0.5;
    }
    m_response_channels = static_cast<int>(buffer->channels.size());
    std::size_t const parts = (buffer->length() + quantum - 1) / quantum;
    for (auto const& ch : buffer->channels) {
        std::vector<std::vector<std::complex<float>>> spectra;
        for (std::size_t p = 0; p < parts; ++p) {
            std::vector<std::complex<float>> x(2 * quantum, 0.0f);
            for (int i = 0; i < quantum; ++i) {
                std::size_t const at = p * quantum + static_cast<std::size_t>(i);
                if (at < ch.size())
                    x[static_cast<std::size_t>(i)] = static_cast<float>(static_cast<double>(ch[at]) * scale);
            }
            fft(x, false);
            spectra.push_back(std::move(x));
        }
        m_partitions.push_back(std::move(spectra));
    }
}

void ConvolverNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t)
{
    silence(outputs[0], 2);
    if (m_partitions.empty())
        return;
    Bus const& in = inputs[0];
    std::size_t const input_channels = in.size() == 1 ? 1 : 2;
    if (m_previous_input.size() != input_channels) {
        m_previous_input.assign(input_channels, std::vector<float>(quantum, 0.0f));
        m_history.assign(input_channels, {});
    }
    std::size_t const parts = m_partitions[0].size();
    // Each input channel's last two quanta as a spectrum (overlap-save),
    // kept for as many quanta as the response has partitions.
    for (std::size_t c = 0; c < input_channels; ++c) {
        std::vector<std::complex<float>> x(2 * quantum);
        for (int i = 0; i < quantum; ++i) {
            x[static_cast<std::size_t>(i)] = m_previous_input[c][static_cast<std::size_t>(i)];
            x[static_cast<std::size_t>(quantum + i)] = in[c][static_cast<std::size_t>(i)];
            m_previous_input[c][static_cast<std::size_t>(i)] = in[c][static_cast<std::size_t>(i)];
        }
        fft(x, false);
        auto& history = m_history[c];
        history.insert(history.begin(), std::move(x));
        if (history.size() > parts)
            history.resize(parts);
    }
    // Which response channel each input feeds each output by (§1.16.3).
    auto convolve = [&](std::size_t input, int response, std::size_t output) {
        std::vector<std::complex<float>> sum(2 * quantum, 0.0f);
        auto const& history = m_history[input];
        auto const& response_parts = m_partitions[static_cast<std::size_t>(response)];
        for (std::size_t p = 0; p < history.size() && p < response_parts.size(); ++p)
            for (std::size_t b = 0; b < sum.size(); ++b)
                sum[b] += history[p][b] * response_parts[p][b];
        fft(sum, true);
        for (int i = 0; i < quantum; ++i)
            outputs[0][output][static_cast<std::size_t>(i)] += sum[static_cast<std::size_t>(quantum + i)].real() / (2 * quantum);
    };
    int const responses = m_response_channels;
    if (responses == 4 && input_channels == 2) {
        convolve(0, 0, 0);
        convolve(0, 1, 1);
        convolve(1, 2, 0);
        convolve(1, 3, 1);
    } else if (responses == 4) {
        convolve(0, 0, 0);
        convolve(0, 1, 1);
    } else if (responses >= 2) {
        convolve(0, 0, 0);
        convolve(input_channels == 2 ? 1 : 0, 1, 1);
    } else if (input_channels == 2) {
        convolve(0, 0, 0);
        convolve(1, 0, 1);
    } else {
        convolve(0, 0, 0);
        outputs[0][1] = outputs[0][0];
    }
}

// --- The script processor (§1.30) ------------------------------------------------------------

ScriptProcessorNode::ScriptProcessorNode(Graph& graph, int size, int inputs, int outputs)
    : Node(graph, 1, 1)
    , buffer_size(size)
    , input_channels(inputs)
    , output_channels(outputs)
{
    channel_count = std::max(inputs, 1);
    count_mode = CountMode::Explicit;
    m_in.assign(static_cast<std::size_t>(std::max(inputs, 1)), std::vector<float>(static_cast<std::size_t>(size), 0.0f));
    m_out.assign(static_cast<std::size_t>(std::max(outputs, 1)), std::vector<float>(static_cast<std::size_t>(size), 0.0f));
    m_next = m_out;
}

void ScriptProcessorNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame)
{
    silence(outputs[0], std::max(output_channels, 1));
    for (int i = 0; i < quantum; ++i) {
        for (std::size_t c = 0; c < m_in.size() && c < inputs[0].size(); ++c)
            m_in[c][static_cast<std::size_t>(m_at)] = inputs[0][c][static_cast<std::size_t>(i)];
        for (std::size_t c = 0; c < m_out.size() && c < outputs[0].size(); ++c)
            outputs[0][c][static_cast<std::size_t>(i)] = m_out[c][static_cast<std::size_t>(m_at)];
        if (++m_at == buffer_size) {
            m_at = 0;
            // The buffer now full is handed over; what the handler made
            // plays during the next one (one buffer of latency, §1.30).
            double const time = static_cast<double>(frame + i + 1 + buffer_size) / graph().sample_rate();
            for (auto& ch : m_next)
                std::fill(ch.begin(), ch.end(), 0.0f);
            if (handler)
                handler(m_in, m_next, time);
            std::swap(m_out, m_next);
        }
    }
}

}
