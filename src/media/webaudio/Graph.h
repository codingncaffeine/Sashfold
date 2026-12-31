#pragma once

// The Web Audio rendering engine (W3C Web Audio API 1.1), with no script
// in it: a graph of nodes rendered a render quantum (128 frames) at a time,
// each node pulling its inputs once a quantum, the connections into each
// input mixed to that input's channel count by the specification's rules
// (§1.5.3: channelCount, channelCountMode, channelInterpretation and the
// speaker up- and down-mixes), and AudioParams computed frame by frame
// from their automation timelines (§1.6.3) plus whatever is connected into
// them. The bindings (src/bindings/WebAudio.cpp) drive it; a context's
// render thread or an offline render runs it. Every edit and every
// quantum holds the graph's mutex.

#include <array>
#include <atomic>
#include <complex>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::media::webaudio {

constexpr int quantum = 128;

// A bus: channels of one quantum each.
using Bus = std::vector<std::array<float, quantum>>;

enum class CountMode { Max,
    ClampedMax,
    Explicit };
enum class Interpretation { Speakers,
    Discrete };

class Graph;
class Node;

// Mixes `from` into `to` (adding), up or down as the interpretation says
// (§1.5.3.1 and §1.5.3.2).
void mix_into(Bus const& from, Bus& to, Interpretation interpretation);

class Param {
public:
    Param(Graph& graph, float default_value, float min_value, float max_value, bool audio_rate);

    float default_value() const { return m_default; }
    float min_value() const { return m_min; }
    float max_value() const { return m_max; }
    bool audio_rate() const { return m_audio_rate; }
    void set_audio_rate(bool a) { m_audio_rate = a; }

    // The automation methods (§1.6.2); false where the specification has
    // them throw (an overlapping curve, a non-positive exponential end).
    // The value setter is setValueAtTime(value, currentTime).
    void set_value(float value);
    float value() const { return m_last; } // the value as of the last quantum rendered (or set)
    bool set_value_at_time(float value, double time);
    bool linear_ramp_to(float value, double time);
    bool exponential_ramp_to(float value, double time);
    bool set_target_at_time(float target, double time, double constant);
    bool set_value_curve_at_time(std::vector<float> values, double time, double duration);
    void cancel_scheduled_values(double time);
    void cancel_and_hold_at_time(double time);

    // Renders this quantum's values, starting at `frame`, into `out` (all
    // 128 for an a-rate param, out[0] alone used for k-rate).
    void render(std::int64_t frame, float* out);
    // Nodes connected into the param: their outputs mixed to mono and added.
    std::vector<std::pair<std::shared_ptr<Node>, int>> inputs;

private:
    struct Event {
        enum Kind { SetValue,
            LinearRamp,
            ExponentialRamp,
            SetTarget,
            SetValueCurve,
            CancelValues };
        Kind kind = SetValue;
        double time = 0;
        float value = 0;
        double constant = 0; // setTarget's time constant
        double duration = 0; // a curve's
        std::vector<float> curve;
        // For a ramp with nothing before it: where and from what it starts.
        double start_time = 0;
        float start_value = 0;
    };
    double value_at(double time) const;
    void insert(Event event);

    Graph& m_graph;
    float m_default;
    float m_min;
    float m_max;
    bool m_audio_rate;
    float m_last;
    std::vector<Event> m_events; // in time order
};

class Node : public std::enable_shared_from_this<Node> {
public:
    Node(Graph& graph, int inputs, int outputs);
    virtual ~Node();

    Graph& graph() { return m_graph; }
    int number_of_inputs() const { return static_cast<int>(m_inputs.size()); }
    int number_of_outputs() const { return static_cast<int>(m_outputs.size()); }

    int channel_count = 2;
    CountMode count_mode = CountMode::Max;
    Interpretation interpretation = Interpretation::Speakers;

    struct Connection {
        std::shared_ptr<Node> from;
        int output = 0;
    };
    // Connections into each input (each from a node's output, once).
    std::vector<std::vector<Connection>>& inputs() { return m_inputs; }
    // This quantum's output buses, rendered on demand.
    Bus const& output(int index, std::int64_t quantum_index);
    // Renders the quantum if it was not yet: all there is to ask of a node
    // without outputs.
    void pull(std::int64_t quantum_index);
    // The params whose inputs a render pulls too.
    virtual std::vector<Param*> params() { return {}; }
    // Whether the node renders though nothing pulls it (an analyser, a
    // script processor): the graph pulls these itself.
    virtual bool pulled_alone() const { return false; }
    // A source done playing: told once, on the render thread.
    std::function<void()> on_ended;

protected:
    // The channel count each output has this quantum, given the inputs'.
    virtual void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) = 0;
    // A delay gives its output before it reads its input (§1.5.2: a cycle
    // through a delay is legal): `produce` writes this quantum's output
    // from what it holds, then `process` takes the input in.
    virtual bool produces_first() const { return false; }
    virtual void produce(std::vector<Bus>&, std::int64_t) { }
    // An input's channel count for this quantum (§1.5.2 computedNumberOfChannels).
    int computed_channels(int input, std::vector<Bus const*> const& sources) const;
    std::vector<Bus>& output_buses() { return m_outputs; }

private:
    void render(std::int64_t quantum_index);

    Graph& m_graph;
    std::vector<std::vector<Connection>> m_inputs;
    std::vector<Bus> m_outputs;
    std::int64_t m_rendered = -1;
    bool m_rendering = false; // on the stack: a cycle without a delay, heard as silence
};

class Graph {
public:
    explicit Graph(float sample_rate);
    ~Graph();

    double sample_rate() const { return static_cast<double>(m_rate); }
    std::int64_t frame() const { return m_frame.load(); }
    double current_time() const { return static_cast<double>(m_frame.load()) / static_cast<double>(m_rate); }
    // Recursive: an offline render calls a script processor's handler on
    // the page's thread with the graph held, and the handler may edit it.
    std::recursive_mutex& mutex() { return m_mutex; }

    void set_destination(std::shared_ptr<Node> destination) { m_destination = std::move(destination); }
    std::shared_ptr<Node> const& destination() const { return m_destination; }
    // Nodes that render with nothing pulling them, while they exist.
    void add_pulled_alone(std::shared_ptr<Node> const& node);
    // Every node made for the context that still exists: what a
    // disconnect() with no destination searches.
    void add_node(std::shared_ptr<Node> const& node) { m_nodes.push_back(node); }
    std::vector<std::shared_ptr<Node>> known_nodes();

    // One render quantum: the destination's output, interleaved, appended
    // to `out` (`channels` wide). The caller holds the mutex.
    void render_quantum(std::vector<float>& out, int channels);

    // Ended callbacks the render produced, to be told on the page's thread.
    std::vector<std::function<void()>> take_notices();
    void notice(std::function<void()> told) { m_notices.push_back(std::move(told)); }

private:
    float m_rate;
    std::atomic<std::int64_t> m_frame { 0 };
    std::int64_t m_quantum = 0;
    std::recursive_mutex m_mutex;
    std::shared_ptr<Node> m_destination;
    std::vector<std::weak_ptr<Node>> m_pulled_alone;
    std::vector<std::weak_ptr<Node>> m_nodes;
    std::vector<std::function<void()>> m_notices;
};

// --- The nodes ----------------------------------------------------------------------

class DestinationNode final : public Node {
public:
    DestinationNode(Graph& graph, int channels);

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;
};

class GainNode final : public Node {
public:
    explicit GainNode(Graph& graph);
    Param gain;
    std::vector<Param*> params() override { return { &gain }; }

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;
};

// AudioScheduledSourceNode's start and stop (§1.20), in frames.
class ScheduledSource : public Node {
public:
    ScheduledSource(Graph& graph, int inputs)
        : Node(graph, inputs, 1)
    {
    }
    bool started = false;
    double start_time = 0;
    std::optional<double> stop_time;
    bool ended = false;

protected:
    // The frames of this quantum the source plays: [first, last).
    std::pair<int, int> playing_frames(std::int64_t frame) const;
    void end();
};

class ConstantSourceNode final : public ScheduledSource {
public:
    explicit ConstantSourceNode(Graph& graph);
    Param offset;
    std::vector<Param*> params() override { return { &offset }; }

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;
};

// A PeriodicWave (§1.27): the real and imaginary Fourier coefficients, and
// the band-limited tables an oscillator reads, made as asked for.
class PeriodicWave {
public:
    PeriodicWave(std::vector<float> real, std::vector<float> imag, bool normalize);
    static std::shared_ptr<PeriodicWave const> built_in(std::string const& type);
    // One period's samples (table_size of them) with the partials below
    // `partials` (a power of two), shared and kept.
    std::vector<float> const& table(int partials) const;
    static constexpr int table_size = 4096;
    int partial_count() const { return static_cast<int>(m_imag.size()); }

private:
    std::vector<float> m_real;
    std::vector<float> m_imag;
    float m_scale = 1;
    mutable std::mutex m_mutex;
    mutable std::vector<std::unique_ptr<std::vector<float>>> m_tables; // by log2(partials)
};

class OscillatorNode final : public ScheduledSource {
public:
    explicit OscillatorNode(Graph& graph);
    Param frequency;
    Param detune;
    std::string type = "sine";
    std::shared_ptr<PeriodicWave const> wave; // custom, or the built-in for `type`
    std::vector<Param*> params() override { return { &frequency, &detune }; }

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;

private:
    double m_phase = 0; // in periods
};

struct AudioData {
    float sample_rate = 44100;
    std::vector<std::vector<float>> channels;
    std::size_t length() const { return channels.empty() ? 0 : channels.front().size(); }
};

class BufferSourceNode final : public ScheduledSource {
public:
    explicit BufferSourceNode(Graph& graph);
    Param playback_rate;
    Param detune;
    std::shared_ptr<AudioData const> buffer; // acquired at start or when set
    bool loop = false;
    double loop_start = 0;
    double loop_end = 0;
    double offset = 0; // start()'s
    std::optional<double> duration; // start()'s
    std::vector<Param*> params() override { return { &playback_rate, &detune }; }

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;

private:
    std::optional<double> m_position; // the playhead, in the buffer's frames
    double m_played = 0; // seconds of buffer time played, for `duration`
};

class AnalyserNode final : public Node {
public:
    explicit AnalyserNode(Graph& graph);
    int fft_size = 2048;
    double min_decibels = -100;
    double max_decibels = -30;
    double smoothing = 0.8;
    bool pulled_alone() const override { return true; }
    // The last fft_size frames of its input, mixed to mono (read under the
    // graph's mutex).
    std::vector<float> recent() const;
    // getFloatFrequencyData's dB values, the smoothing carried between calls
    // (§1.8.5); computed at most once a quantum.
    std::vector<float> frequency_data();

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;

private:
    std::vector<float> m_ring = std::vector<float>(32768, 0.0f);
    std::size_t m_at = 0;
    std::vector<float> m_smoothed;
    std::int64_t m_last_frequency_frame = -1;
    std::vector<float> m_last_frequency;
    std::int64_t m_frame = 0;
};

// --- The rest of the nodes (Nodes.cpp) ----------------------------------------------------

class ChannelSplitterNode final : public Node {
public:
    ChannelSplitterNode(Graph& graph, int outputs);

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;
};

class ChannelMergerNode final : public Node {
public:
    ChannelMergerNode(Graph& graph, int inputs);

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;
};

class DelayNode final : public Node {
public:
    DelayNode(Graph& graph, double max_delay);
    Param delay_time;
    double max_delay;
    std::vector<Param*> params() override { return { &delay_time }; }

protected:
    bool produces_first() const override { return true; }
    void produce(std::vector<Bus>& outputs, std::int64_t frame) override;
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;

private:
    std::vector<std::vector<float>> m_ring; // by channel
    std::int64_t m_written = 0; // frames written
};

class StereoPannerNode final : public Node {
public:
    explicit StereoPannerNode(Graph& graph);
    Param pan;
    std::vector<Param*> params() override { return { &pan }; }

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;
};

// The listener every panner of a context hears from (§1.17).
struct Listener {
    explicit Listener(Graph& graph);
    Param position_x, position_y, position_z;
    Param forward_x, forward_y, forward_z;
    Param up_x, up_y, up_z;
};

class PannerNode final : public Node {
public:
    PannerNode(Graph& graph, Listener& listener);
    Param position_x, position_y, position_z;
    Param orientation_x, orientation_y, orientation_z;
    std::string panning_model = "equalpower";
    std::string distance_model = "inverse";
    double ref_distance = 1;
    double max_distance = 10000;
    double rolloff_factor = 1;
    double cone_inner_angle = 360;
    double cone_outer_angle = 360;
    double cone_outer_gain = 0;
    std::vector<Param*> params() override
    {
        return { &position_x, &position_y, &position_z, &orientation_x, &orientation_y, &orientation_z };
    }

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;

private:
    Listener& m_listener;
};

class BiquadFilterNode final : public Node {
public:
    explicit BiquadFilterNode(Graph& graph);
    Param frequency, detune, q, gain;
    std::string type = "lowpass";
    std::vector<Param*> params() override { return { &frequency, &detune, &q, &gain }; }
    // The filter's response at each frequency (Hz), for the params' current values.
    void frequency_response(std::vector<float> const& hz, std::vector<float>& magnitude, std::vector<float>& phase);

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;

private:
    std::array<double, 6> coefficients(double f, double d, double q, double g) const; // b0 b1 b2 a1 a2 (normalized), and unused
    std::vector<std::array<double, 4>> m_state; // x1 x2 y1 y2 by channel
};

class IIRFilterNode final : public Node {
public:
    IIRFilterNode(Graph& graph, std::vector<double> feedforward, std::vector<double> feedback);
    void frequency_response(std::vector<float> const& hz, std::vector<float>& magnitude, std::vector<float>& phase) const;

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;

private:
    std::vector<double> m_b, m_a; // normalized by a[0]
    std::vector<std::vector<double>> m_x, m_y; // by channel, the last samples
};

class WaveShaperNode final : public Node {
public:
    explicit WaveShaperNode(Graph& graph);
    std::vector<float> curve;
    int oversample = 1; // 1, 2 or 4

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;
};

class DynamicsCompressorNode final : public Node {
public:
    explicit DynamicsCompressorNode(Graph& graph);
    Param threshold, knee, ratio, attack, release;
    float reduction = 0; // dB, the last quantum's
    std::vector<Param*> params() override { return { &threshold, &knee, &ratio, &attack, &release }; }

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;

private:
    double m_envelope = 0; // the gain reduction in dB, smoothed
};

class ConvolverNode final : public Node {
public:
    explicit ConvolverNode(Graph& graph);
    // The response, scaled already when normalize is on; its partitions'
    // spectra are made here.
    void set_buffer(std::shared_ptr<AudioData const> buffer, bool normalize);
    bool has_buffer() const { return !m_partitions.empty(); }

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;

private:
    int m_response_channels = 0;
    // By response channel, each partition of 128 frames as a 256-point spectrum.
    std::vector<std::vector<std::vector<std::complex<float>>>> m_partitions;
    // By output path, the input spectra of the last partitions, newest first.
    std::vector<std::vector<std::vector<std::complex<float>>>> m_history;
    std::vector<std::vector<float>> m_previous_input; // the last quantum, by input channel
};

// ScriptProcessorNode (§1.30): the input gathered a buffer at a time and
// handed to `handler`, whose output plays during the next buffer.
class ScriptProcessorNode final : public Node {
public:
    ScriptProcessorNode(Graph& graph, int buffer_size, int inputs, int outputs);
    int buffer_size;
    int input_channels;
    int output_channels;
    // Called with a buffer of input (planar) and the time it plays at; fills
    // `output` (planar) for the buffer to come. Called on the render thread
    // for an offline context (the page's own thread then), else it hands
    // the work to the page and leaves `output` as it was.
    std::function<void(std::vector<std::vector<float>> const& input, std::vector<std::vector<float>>& output, double time)> handler;
    bool pulled_alone() const override { return true; }

protected:
    void process(std::vector<Bus> const& inputs, std::vector<Bus>& outputs, std::int64_t frame) override;

private:
    std::vector<std::vector<float>> m_in, m_out, m_next;
    int m_at = 0;
};

}
