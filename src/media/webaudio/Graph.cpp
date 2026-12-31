#include "media/webaudio/Graph.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <numbers>
#include <utility>

namespace sashfold::media::webaudio {

namespace {

constexpr float root_half = 0.70710678118654752f;

// The first frame at or after a time in frames (`seconds × rate`), held
// inside what a frame count can say: a source started at 1e300 seconds
// starts never, not at an undefined frame.
std::int64_t frame_at(double frames)
{
    double const f = std::ceil(frames - 1e-9);
    if (!(f < 4e18))
        return std::numeric_limits<std::int64_t>::max() / 2;
    if (f < -4e18)
        return std::numeric_limits<std::int64_t>::min() / 2;
    return static_cast<std::int64_t>(f);
}

void zero(Bus& bus, int channels)
{
    bus.resize(static_cast<std::size_t>(std::max(channels, 1)));
    for (auto& ch : bus)
        ch.fill(0.0f);
}

} // namespace

// §1.5.3: speaker layouts mono (1), stereo (2), quad (4) and 5.1 (6) mix by
// the specification's matrices; anything else, or discrete, copies the
// channels it has in common and leaves the rest silent.
void mix_into(Bus const& from, Bus& to, Interpretation interpretation)
{
    std::size_t const n = from.size();
    std::size_t const m = to.size();
    auto add = [&](std::size_t dst, std::size_t src, float k) {
        for (int i = 0; i < quantum; ++i)
            to[dst][static_cast<std::size_t>(i)] += k * from[src][static_cast<std::size_t>(i)];
    };
    bool const speakers = interpretation == Interpretation::Speakers;
    auto layout = [](std::size_t c) { return c == 1 || c == 2 || c == 4 || c == 6; };
    if (n == m || !speakers || !layout(n) || !layout(m)) {
        for (std::size_t c = 0; c < std::min(n, m); ++c)
            add(c, c, 1.0f);
        return;
    }
    if (n < m) {
        // Up-mixing (§1.5.3.1).
        if (n == 1) {
            if (m == 6)
                add(2, 0, 1.0f); // the centre
            else {
                add(0, 0, 1.0f);
                add(1, 0, 1.0f);
            }
        } else if (n == 2) {
            add(0, 0, 1.0f);
            add(1, 1, 1.0f);
        } else { // quad to 5.1: L R SL SR to L R . . SL SR
            add(0, 0, 1.0f);
            add(1, 1, 1.0f);
            add(4, 2, 1.0f);
            add(5, 3, 1.0f);
        }
        return;
    }
    // Down-mixing (§1.5.3.2).
    if (m == 1) {
        if (n == 2) {
            add(0, 0, 0.5f);
            add(0, 1, 0.5f);
        } else if (n == 4) {
            for (std::size_t c = 0; c < 4; ++c)
                add(0, c, 0.25f);
        } else { // 5.1
            add(0, 0, root_half);
            add(0, 1, root_half);
            add(0, 2, 1.0f);
            add(0, 4, 0.5f);
            add(0, 5, 0.5f);
        }
    } else if (m == 2) {
        if (n == 4) {
            add(0, 0, 0.5f);
            add(0, 2, 0.5f);
            add(1, 1, 0.5f);
            add(1, 3, 0.5f);
        } else { // 5.1
            add(0, 0, 1.0f);
            add(0, 2, root_half);
            add(0, 4, root_half);
            add(1, 1, 1.0f);
            add(1, 2, root_half);
            add(1, 5, root_half);
        }
    } else { // 5.1 to quad
        add(0, 0, 1.0f);
        add(0, 2, root_half);
        add(1, 1, 1.0f);
        add(1, 2, root_half);
        add(2, 4, 1.0f);
        add(3, 5, 1.0f);
    }
}

// --- AudioParam -----------------------------------------------------------------------

Param::Param(Graph& graph, float default_value, float min_value, float max_value, bool audio_rate)
    : m_graph(graph)
    , m_default(default_value)
    , m_min(min_value)
    , m_max(max_value)
    , m_audio_rate(audio_rate)
    , m_last(default_value)
{
}

void Param::insert(Event event)
{
    // After every event at the same time (§1.6.2: events of equal time are
    // kept in the order they were added).
    auto at = std::upper_bound(m_events.begin(), m_events.end(), event.time, [](double t, Event const& e) { return t < e.time; });
    m_events.insert(at, std::move(event));
}

void Param::set_value(float value)
{
    m_last = value;
    set_value_at_time(value, m_graph.current_time());
}

bool Param::set_value_at_time(float value, double time)
{
    Event e;
    e.kind = Event::SetValue;
    e.time = time;
    e.value = value;
    insert(std::move(e));
    return true;
}

bool Param::linear_ramp_to(float value, double time)
{
    Event e;
    e.kind = Event::LinearRamp;
    e.time = time;
    e.value = value;
    e.start_time = m_graph.current_time();
    e.start_value = static_cast<float>(value_at(e.start_time));
    insert(std::move(e));
    return true;
}

bool Param::exponential_ramp_to(float value, double time)
{
    if (value == 0)
        return false;
    Event e;
    e.kind = Event::ExponentialRamp;
    e.time = time;
    e.value = value;
    e.start_time = m_graph.current_time();
    e.start_value = static_cast<float>(value_at(e.start_time));
    insert(std::move(e));
    return true;
}

bool Param::set_target_at_time(float target, double time, double constant)
{
    Event e;
    e.kind = Event::SetTarget;
    e.time = time;
    e.value = target;
    e.constant = constant;
    insert(std::move(e));
    return true;
}

bool Param::set_value_curve_at_time(std::vector<float> values, double time, double duration)
{
    if (values.size() < 2 || duration <= 0)
        return false;
    // No event may fall inside a curve, nor a curve over another event.
    for (Event const& e : m_events) {
        if (e.kind == Event::SetValueCurve && time < e.time + e.duration && time + duration > e.time)
            return false;
        if (e.time > time && e.time < time + duration)
            return false;
    }
    Event e;
    e.kind = Event::SetValueCurve;
    e.time = time;
    e.duration = duration;
    e.curve = std::move(values);
    e.value = e.curve.back();
    insert(std::move(e));
    // Its end holds its last value (§1.6.2: an implicit setValueAtTime).
    set_value_at_time(e.value, time + duration);
    return true;
}

void Param::cancel_scheduled_values(double time)
{
    std::erase_if(m_events, [time](Event const& e) { return e.time >= time; });
}

void Param::cancel_and_hold_at_time(double time)
{
    float const held = static_cast<float>(value_at(time));
    // A ramp ending after `time` is cut there, holding where it had come.
    std::erase_if(m_events, [time](Event const& e) { return e.time > time && e.kind != Event::LinearRamp && e.kind != Event::ExponentialRamp; });
    for (Event& e : m_events) {
        if ((e.kind == Event::LinearRamp || e.kind == Event::ExponentialRamp) && e.time > time) {
            e.kind = Event::LinearRamp;
            e.time = time;
            e.value = held;
        }
    }
    std::erase_if(m_events, [time](Event const& e) { return e.time > time; });
    set_value_at_time(held, time);
}

// The intrinsic value at `time` (§1.6.3): the event in force then, a ramp
// toward the next if that is a ramp.
double Param::value_at(double time) const
{
    // The first event after `time`.
    std::size_t next = 0;
    while (next < m_events.size() && m_events[next].time <= time)
        ++next;
    // The value where the events before `index` leave off, and when.
    auto end_of = [&](std::size_t index, auto const& self) -> std::pair<double, double> {
        if (index == 0)
            return { 0.0, static_cast<double>(m_default) };
        Event const& e = m_events[index - 1];
        switch (e.kind) {
        case Event::SetTarget: {
            // A target approach has no end: its value where it starts.
            auto const [t0, v0] = self(index - 1, self);
            (void)t0;
            return { e.time, v0 };
        }
        case Event::SetValueCurve:
            return { e.time + e.duration, e.curve.back() };
        default:
            return { e.time, e.value };
        }
    };
    if (next < m_events.size()) {
        Event const& ramp = m_events[next];
        if (ramp.kind == Event::LinearRamp || ramp.kind == Event::ExponentialRamp) {
            double t0, v0;
            if (next == 0) {
                t0 = ramp.start_time;
                v0 = static_cast<double>(ramp.start_value);
            } else {
                Event const& before = m_events[next - 1];
                if (before.kind == Event::SetTarget) {
                    // From where the approach has come by the ramp's start.
                    auto const [tt, vt] = end_of(next - 1, end_of);
                    (void)tt;
                    t0 = before.time;
                    double const target = static_cast<double>(before.value);
                    v0 = target + (vt - target) * std::exp(-(t0 - before.time) / std::max(before.constant, 1e-12));
                } else {
                    std::tie(t0, v0) = end_of(next, end_of);
                }
            }
            double const t1 = ramp.time;
            double const v1 = static_cast<double>(ramp.value);
            if (time < t0)
                return v0;
            if (t1 <= t0)
                return v1;
            double const share = (time - t0) / (t1 - t0);
            if (ramp.kind == Event::LinearRamp)
                return v0 + (v1 - v0) * share;
            if (v0 * v1 <= 0)
                return v0;
            return v0 * std::pow(v1 / v0, share);
        }
    }
    if (next == 0)
        return static_cast<double>(m_default);
    Event const& e = m_events[next - 1];
    switch (e.kind) {
    case Event::SetTarget: {
        auto const [t0, v0] = end_of(next - 1, end_of);
        (void)t0;
        if (e.constant <= 0)
            return static_cast<double>(e.value);
        double const target = static_cast<double>(e.value);
        return target + (v0 - target) * std::exp(-(time - e.time) / e.constant);
    }
    case Event::SetValueCurve: {
        if (time >= e.time + e.duration)
            return static_cast<double>(e.curve.back());
        double const position = (time - e.time) * static_cast<double>(e.curve.size() - 1) / e.duration;
        std::size_t const k = static_cast<std::size_t>(position);
        if (k + 1 >= e.curve.size())
            return static_cast<double>(e.curve.back());
        double const frac = position - static_cast<double>(k);
        double const a = static_cast<double>(e.curve[k]), b = static_cast<double>(e.curve[k + 1]);
        return a + (b - a) * frac;
    }
    default:
        return static_cast<double>(e.value);
    }
}

void Param::render(std::int64_t frame, float* out)
{
    double const rate = m_graph.sample_rate();
    int const frames = m_audio_rate ? quantum : 1;
    for (int i = 0; i < frames; ++i)
        out[i] = static_cast<float>(value_at(static_cast<double>(frame + i) / rate));
    if (!m_audio_rate)
        std::fill(out + 1, out + quantum, out[0]);
    m_last = std::clamp(out[0], m_min, m_max);
    // What is connected into the param, mixed to mono and added (§1.6.4).
    if (!inputs.empty()) {
        std::int64_t const q = frame / quantum;
        Bus mono;
        zero(mono, 1);
        for (auto const& [node, output] : inputs)
            mix_into(node->output(output, q), mono, Interpretation::Speakers);
        for (int i = 0; i < quantum; ++i)
            out[i] += m_audio_rate ? mono[0][static_cast<std::size_t>(i)] : mono[0][0];
    }
    for (int i = 0; i < quantum; ++i)
        out[i] = std::clamp(std::isfinite(out[i]) ? out[i] : 0.0f, m_min, m_max);
}

// --- Nodes ------------------------------------------------------------------------------

Node::Node(Graph& graph, int inputs, int outputs)
    : m_graph(graph)
    , m_inputs(static_cast<std::size_t>(inputs))
    , m_outputs(static_cast<std::size_t>(outputs))
{
    for (Bus& bus : m_outputs)
        zero(bus, 1);
}

Node::~Node() = default;

int Node::computed_channels(int, std::vector<Bus const*> const& sources) const
{
    int max = 1;
    for (Bus const* b : sources)
        max = std::max(max, static_cast<int>(b->size()));
    switch (count_mode) {
    case CountMode::Max: return max;
    case CountMode::ClampedMax: return std::min(max, channel_count);
    case CountMode::Explicit: return channel_count;
    }
    return max;
}

void Node::pull(std::int64_t quantum_index)
{
    if (m_rendered != quantum_index)
        render(quantum_index);
}

Bus const& Node::output(int index, std::int64_t quantum_index)
{
    pull(quantum_index);
    return m_outputs[static_cast<std::size_t>(index)];
}

void Node::render(std::int64_t quantum_index)
{
    if (m_rendering) {
        // Pulled again from inside its own render: a cycle with no delay in
        // it, which the specification mutes.
        for (Bus& bus : m_outputs)
            zero(bus, 1);
        return;
    }
    if (produces_first()) {
        produce(m_outputs, quantum_index * quantum);
        m_rendered = quantum_index; // a cycle back to it reads what it gave
    }
    m_rendering = true;
    std::vector<Bus> inputs(m_inputs.size());
    for (std::size_t i = 0; i < m_inputs.size(); ++i) {
        std::vector<Bus const*> sources;
        for (Connection const& c : m_inputs[i])
            sources.push_back(&c.from->output(c.output, quantum_index));
        zero(inputs[i], computed_channels(static_cast<int>(i), sources));
        if (sources.empty() && count_mode != CountMode::Explicit)
            continue;
        for (Bus const* b : sources)
            mix_into(*b, inputs[i], interpretation);
    }
    process(inputs, m_outputs, quantum_index * quantum);
    m_rendered = quantum_index;
    m_rendering = false;
}

Graph::Graph(float sample_rate)
    : m_rate(sample_rate)
{
}

// The connections are shared pointers, so a cycle (a feedback loop through
// a delay, or two gains wired to each other) would keep its nodes alive
// after the context: every connection the graph knows of is let go here.
Graph::~Graph()
{
    for (std::weak_ptr<Node> const& weak : m_nodes) {
        std::shared_ptr<Node> const node = weak.lock();
        if (!node)
            continue;
        for (auto& input : node->inputs())
            input.clear();
        for (Param* param : node->params())
            param->inputs.clear();
    }
    if (m_destination)
        for (auto& input : m_destination->inputs())
            input.clear();
}

void Graph::add_pulled_alone(std::shared_ptr<Node> const& node)
{
    m_pulled_alone.push_back(node);
}

void Graph::render_quantum(std::vector<float>& out, int channels)
{
    std::int64_t const q = m_quantum;
    std::size_t const start = out.size();
    out.resize(start + static_cast<std::size_t>(quantum * channels), 0.0f);
    if (m_destination) {
        Bus const& bus = m_destination->output(0, q);
        for (int c = 0; c < channels && c < static_cast<int>(bus.size()); ++c)
            for (int i = 0; i < quantum; ++i)
                out[start + static_cast<std::size_t>(i * channels + c)] = bus[static_cast<std::size_t>(c)][static_cast<std::size_t>(i)];
    }
    std::erase_if(m_pulled_alone, [&](std::weak_ptr<Node> const& w) {
        std::shared_ptr<Node> const node = w.lock();
        if (!node)
            return true;
        node->pull(q);
        return false;
    });
    ++m_quantum;
    m_frame.store(m_quantum * quantum);
}

std::vector<std::shared_ptr<Node>> Graph::known_nodes()
{
    std::vector<std::shared_ptr<Node>> out;
    std::erase_if(m_nodes, [&](std::weak_ptr<Node> const& w) {
        std::shared_ptr<Node> node = w.lock();
        if (!node)
            return true;
        out.push_back(std::move(node));
        return false;
    });
    return out;
}

std::vector<std::function<void()>> Graph::take_notices()
{
    return std::exchange(m_notices, {});
}

DestinationNode::DestinationNode(Graph& graph, int channels)
    : Node(graph, 1, 1)
{
    channel_count = channels;
    count_mode = CountMode::Explicit;
}

void DestinationNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t)
{
    outputs[0] = inputs[0];
}

GainNode::GainNode(Graph& graph)
    : Node(graph, 1, 1)
    , gain(graph, 1.0f, -std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), true)
{
}

void GainNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame)
{
    std::array<float, quantum> g {};
    gain.render(frame, g.data());
    Bus& out = outputs[0];
    out = inputs[0];
    for (auto& ch : out)
        for (int i = 0; i < quantum; ++i)
            ch[static_cast<std::size_t>(i)] *= g[static_cast<std::size_t>(i)];
}

std::pair<int, int> ScheduledSource::playing_frames(std::int64_t frame) const
{
    if (!started)
        return { 0, 0 };
    double const rate = const_cast<ScheduledSource*>(this)->graph().sample_rate();
    auto const start_frame = frame_at(start_time * rate);
    std::int64_t const stop_frame = stop_time ? frame_at(std::max(*stop_time, start_time) * rate)
                                              : std::numeric_limits<std::int64_t>::max();
    auto const first = static_cast<int>(std::clamp<std::int64_t>(start_frame - frame, 0, quantum));
    auto const last = static_cast<int>(std::clamp<std::int64_t>(stop_frame - frame, 0, quantum));
    return { first, std::max(first, last) };
}

void ScheduledSource::end()
{
    if (ended)
        return;
    ended = true;
    if (on_ended)
        graph().notice(on_ended);
}

ConstantSourceNode::ConstantSourceNode(Graph& graph)
    : ScheduledSource(graph, 0)
    , offset(graph, 1.0f, -std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), true)
{
}

void ConstantSourceNode::process(std::vector<Bus> const&, std::vector<Bus>& outputs, std::int64_t frame)
{
    zero(outputs[0], 1);
    auto const [first, last] = playing_frames(frame);
    if (first < last) {
        std::array<float, quantum> v {};
        offset.render(frame, v.data());
        for (int i = first; i < last; ++i)
            outputs[0][0][static_cast<std::size_t>(i)] = v[static_cast<std::size_t>(i)];
    }
    if (started && stop_time && last < quantum && frame + last >= frame_at(*stop_time * graph().sample_rate()))
        end();
}

// --- PeriodicWave and the oscillator ------------------------------------------------------

PeriodicWave::PeriodicWave(std::vector<float> real, std::vector<float> imag, bool normalize)
    : m_real(std::move(real))
    , m_imag(std::move(imag))
{
    m_real.resize(std::max(m_real.size(), m_imag.size()), 0.0f);
    m_imag.resize(m_real.size(), 0.0f);
    if (normalize) {
        // Scaled so the full waveform's peak is one (§1.27.1).
        std::vector<float> const& full = table(1 << 15);
        float peak = 0;
        for (float v : full)
            peak = std::max(peak, std::abs(v));
        std::lock_guard const lock(m_mutex);
        m_scale = peak > 0 ? 1.0f / peak : 1.0f;
        m_tables.clear();
    }
}

std::shared_ptr<PeriodicWave const> PeriodicWave::built_in(std::string const& type)
{
    // The built-in waveforms' Fourier series (§1.27.4), 2048 partials.
    static std::mutex made_mutex;
    static std::shared_ptr<PeriodicWave const> square, sawtooth, triangle, sine;
    std::lock_guard const lock(made_mutex);
    auto make = [](std::string const& t) {
        int const n = 2048;
        std::vector<float> real(n, 0.0f), imag(n, 0.0f);
        double const pi = std::numbers::pi;
        for (int k = 1; k < n; ++k) {
            double b = 0;
            if (t == "sine")
                b = k == 1 ? 1 : 0;
            else if (t == "square")
                b = 2.0 / (pi * k) * (1 - ((k & 1) ? -1 : 1));
            else if (t == "sawtooth")
                b = ((k & 1) ? 2.0 : -2.0) / (pi * k);
            else // triangle
                b = 8 * std::sin(pi * k / 2) / ((pi * k) * (pi * k));
            imag[static_cast<std::size_t>(k)] = static_cast<float>(b);
        }
        return std::make_shared<PeriodicWave const>(std::move(real), std::move(imag), false);
    };
    auto& slot = type == "square" ? square : type == "sawtooth" ? sawtooth : type == "triangle" ? triangle : sine;
    if (!slot)
        slot = make(type == "square" || type == "sawtooth" || type == "triangle" ? type : "sine");
    return slot;
}

std::vector<float> const& PeriodicWave::table(int partials) const
{
    int level = 0;
    while ((1 << level) < partials && level < 20)
        ++level;
    std::lock_guard const lock(m_mutex);
    if (m_tables.size() <= static_cast<std::size_t>(level))
        m_tables.resize(static_cast<std::size_t>(level) + 1);
    auto& slot = m_tables[static_cast<std::size_t>(level)];
    if (!slot) {
        auto made = std::make_unique<std::vector<float>>(table_size, 0.0f);
        int const count = std::min(1 << level, static_cast<int>(m_imag.size()) - 1);
        double const pi2 = 2 * std::numbers::pi;
        for (int k = 1; k <= count; ++k) {
            double const a = static_cast<double>(m_real[static_cast<std::size_t>(k)]);
            double const b = static_cast<double>(m_imag[static_cast<std::size_t>(k)]);
            if (a == 0 && b == 0)
                continue;
            for (int i = 0; i < table_size; ++i) {
                double const phase = pi2 * static_cast<double>(k) * i / table_size;
                (*made)[static_cast<std::size_t>(i)] += static_cast<float>(a * std::cos(phase) + b * std::sin(phase));
            }
        }
        for (float& v : *made)
            v *= m_scale;
        slot = std::move(made);
    }
    return *slot;
}

OscillatorNode::OscillatorNode(Graph& graph)
    : ScheduledSource(graph, 0)
    , frequency(graph, 440.0f, -graph.sample_rate() / 2, graph.sample_rate() / 2, true)
    , detune(graph, 0.0f, -153600.0f, 153600.0f, true)
{
}

void OscillatorNode::process(std::vector<Bus> const&, std::vector<Bus>& outputs, std::int64_t frame)
{
    zero(outputs[0], 1);
    auto const [first, last] = playing_frames(frame);
    if (first < last) {
        std::array<float, quantum> f {}, d {};
        frequency.render(frame, f.data());
        detune.render(frame, d.data());
        double const rate = graph().sample_rate();
        double const nyquist = rate / 2;
        bool const plain_sine = !wave && type == "sine";
        std::shared_ptr<PeriodicWave const> const shape = wave ? wave : PeriodicWave::built_in(type);
        for (int i = first; i < last; ++i) {
            double const hz = static_cast<double>(f[static_cast<std::size_t>(i)]) * std::exp2(static_cast<double>(d[static_cast<std::size_t>(i)]) / 1200.0);
            float value = 0;
            if (plain_sine) {
                value = static_cast<float>(std::sin(2 * std::numbers::pi * m_phase));
            } else if (std::abs(hz) > 0 && std::abs(hz) < nyquist) {
                int const partials = static_cast<int>(nyquist / std::abs(hz));
                // The table with no partial above the Nyquist frequency.
                int power = 1;
                while (power * 2 <= partials)
                    power *= 2;
                std::vector<float> const& table = shape->table(power);
                double const at = m_phase * PeriodicWave::table_size;
                auto const k = static_cast<std::size_t>(at);
                double const frac = at - static_cast<double>(k);
                double const a = static_cast<double>(table[k % PeriodicWave::table_size]);
                double const b = static_cast<double>(table[(k + 1) % PeriodicWave::table_size]);
                value = static_cast<float>(a + (b - a) * frac);
            }
            outputs[0][0][static_cast<std::size_t>(i)] = value;
            m_phase += hz / rate;
            m_phase -= std::floor(m_phase);
        }
    }
    if (started && stop_time && frame + quantum >= frame_at(*stop_time * graph().sample_rate()))
        end();
}

// --- The buffer source ---------------------------------------------------------------------

BufferSourceNode::BufferSourceNode(Graph& graph)
    : ScheduledSource(graph, 0)
    , playback_rate(graph, 1.0f, -std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), false)
    , detune(graph, 0.0f, -std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), false)
{
}

void BufferSourceNode::process(std::vector<Bus> const&, std::vector<Bus>& outputs, std::int64_t frame)
{
    int const channels = buffer ? static_cast<int>(buffer->channels.size()) : 1;
    zero(outputs[0], channels);
    auto [first, last] = playing_frames(frame);
    if (!buffer || buffer->length() == 0 || ended || first >= last) {
        if (started && buffer && !ended && stop_time && frame + quantum >= frame_at(*stop_time * graph().sample_rate()))
            end();
        if (started && !buffer && stop_time && frame + quantum >= frame_at(*stop_time * graph().sample_rate()))
            end();
        return;
    }
    double const rate = graph().sample_rate();
    std::array<float, quantum> pr {}, dt {};
    playback_rate.render(frame, pr.data());
    detune.render(frame, dt.data());
    double const buffer_rate = static_cast<double>(buffer->sample_rate);
    double const step = static_cast<double>(pr[0]) * std::exp2(static_cast<double>(dt[0]) / 1200.0) * buffer_rate / rate;
    double const length = static_cast<double>(buffer->length());
    double const lb = loop && loop_end > loop_start && loop_end > 0 ? std::clamp(loop_start * buffer_rate, 0.0, length) : 0.0;
    double const le = loop && loop_end > loop_start && loop_end > 0 ? std::clamp(loop_end * buffer_rate, 0.0, length) : length;
    if (!m_position) {
        // Where playback begins: the offset, and the start's own fraction of
        // a frame played already (sub-sample accurate start, §1.9.3).
        double const exact = start_time * rate;
        double const begin = std::ceil(exact - 1e-9);
        m_position = std::clamp(offset * buffer_rate, 0.0, length) + (begin - exact) * step;
    }
    double position = *m_position;
    for (int i = first; i < last; ++i) {
        if (duration && m_played >= *duration) {
            end();
            last = i;
            break;
        }
        if (loop && le > lb) {
            while (position >= le)
                position -= le - lb;
            while (position < lb && step < 0)
                position += le - lb;
        } else if (position >= length || position < 0) {
            end();
            last = i;
            break;
        }
        auto const k = static_cast<std::size_t>(std::floor(position));
        double const frac = position - std::floor(position);
        for (int c = 0; c < channels; ++c) {
            std::vector<float> const& data = buffer->channels[static_cast<std::size_t>(c)];
            double const a = static_cast<double>(data[std::min(k, data.size() - 1)]);
            std::size_t next = k + 1;
            if (loop && le > lb && static_cast<double>(next) >= le)
                next = static_cast<std::size_t>(lb);
            double const b = next < data.size() ? static_cast<double>(data[next]) : 0.0;
            outputs[0][static_cast<std::size_t>(c)][static_cast<std::size_t>(i)] = static_cast<float>(frac == 0 ? a : a + (b - a) * frac);
        }
        position += step;
        m_played += std::abs(step) / buffer_rate;
    }
    m_position = position;
    if (stop_time && frame + quantum >= frame_at(*stop_time * rate))
        end();
}

// --- The analyser ------------------------------------------------------------------------

AnalyserNode::AnalyserNode(Graph& graph)
    : Node(graph, 1, 1)
{
    channel_count = 2;
    count_mode = CountMode::Max;
}

void AnalyserNode::process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame)
{
    outputs[0] = inputs[0];
    Bus mono;
    zero(mono, 1);
    mix_into(inputs[0], mono, Interpretation::Speakers);
    for (int i = 0; i < quantum; ++i) {
        m_ring[m_at] = mono[0][static_cast<std::size_t>(i)];
        m_at = (m_at + 1) % m_ring.size();
    }
    m_frame = frame + quantum;
}

std::vector<float> AnalyserNode::recent() const
{
    std::vector<float> out(static_cast<std::size_t>(fft_size));
    std::size_t const n = m_ring.size();
    for (int i = 0; i < fft_size; ++i)
        out[static_cast<std::size_t>(i)] = m_ring[(m_at + n - static_cast<std::size_t>(fft_size) + static_cast<std::size_t>(i)) % n];
    return out;
}

std::vector<float> AnalyserNode::frequency_data()
{
    // Once a quantum: asking twice in one gives the same answer, the
    // smoothing not run again (§1.8.5).
    if (m_last_frequency_frame == m_frame && m_last_frequency.size() == static_cast<std::size_t>(fft_size / 2))
        return m_last_frequency;
    std::vector<float> const time = recent();
    std::size_t const n = time.size();
    std::vector<std::complex<double>> x(n);
    double const pi2 = 2 * std::numbers::pi;
    for (std::size_t i = 0; i < n; ++i) {
        // The Blackman window, α = 0.16.
        double const w = 0.42 - 0.5 * std::cos(pi2 * static_cast<double>(i) / static_cast<double>(n)) + 0.08 * std::cos(2 * pi2 * static_cast<double>(i) / static_cast<double>(n));
        x[i] = static_cast<double>(time[i]) * w;
    }
    // An in-place radix-2 FFT.
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j)
            std::swap(x[i], x[j]);
    }
    for (std::size_t len = 2; len <= n; len <<= 1) {
        std::complex<double> const w = std::polar(1.0, -pi2 / static_cast<double>(len));
        for (std::size_t i = 0; i < n; i += len) {
            std::complex<double> wk = 1;
            for (std::size_t k = 0; k < len / 2; ++k) {
                std::complex<double> const u = x[i + k];
                std::complex<double> const v = x[i + k + len / 2] * wk;
                x[i + k] = u + v;
                x[i + k + len / 2] = u - v;
                wk *= w;
            }
        }
    }
    std::size_t const bins = n / 2;
    if (m_smoothed.size() != bins)
        m_smoothed.assign(bins, 0.0f);
    std::vector<float> db(bins);
    for (std::size_t k = 0; k < bins; ++k) {
        double const magnitude = std::abs(x[k]) / static_cast<double>(n);
        double s = smoothing * static_cast<double>(m_smoothed[k]) + (1 - smoothing) * magnitude;
        if (!std::isfinite(s))
            s = 0;
        m_smoothed[k] = static_cast<float>(s);
        db[k] = static_cast<float>(20 * std::log10(s));
    }
    m_last_frequency_frame = m_frame;
    m_last_frequency = db;
    return db;
}

}
