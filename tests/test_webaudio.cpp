#include "Test.h"

#include "media/webaudio/Graph.h"

#include <cmath>
#include <numbers>
#include <vector>

// The Web Audio engine without script: a graph rendered quantum by
// quantum, checked against the arithmetic the specification gives —
// a constant through a gain, a sine to the sample, AudioParam ramps and
// target curves at their formulas, a buffer played back exactly and its
// end told, the speaker down-mix, and a cycle without a delay muted
// rather than hanging.

using namespace sashfold;
using namespace sashfold::media::webaudio;

namespace {

std::vector<float> render(Graph& graph, int quanta, int channels = 2)
{
    std::vector<float> out;
    std::lock_guard const lock(graph.mutex());
    for (int q = 0; q < quanta; ++q)
        graph.render_quantum(out, channels);
    return out;
}

void check_constant_through_gain()
{
    Graph graph(48000);
    auto destination = std::make_shared<DestinationNode>(graph, 2);
    graph.set_destination(destination);
    auto source = std::make_shared<ConstantSourceNode>(graph);
    auto gain = std::make_shared<GainNode>(graph);
    source->offset.set_value(0.25f);
    gain->gain.set_value(2.0f);
    gain->inputs()[0].push_back({ source, 0 });
    destination->inputs()[0].push_back({ gain, 0 });
    source->started = true;
    source->start_time = 100.0 / 48000; // frame 100
    std::vector<float> const out = render(graph, 2);
    // Mono up-mixed to stereo: both sides.
    CHECK_EQ(out[2 * 99], 0.0f);
    CHECK_EQ(out[2 * 100], 0.5f);
    CHECK_EQ(out[2 * 100 + 1], 0.5f);
    CHECK_EQ(out[2 * 255], 0.5f);
}

void check_sine()
{
    Graph graph(48000);
    auto destination = std::make_shared<DestinationNode>(graph, 1);
    graph.set_destination(destination);
    auto osc = std::make_shared<OscillatorNode>(graph);
    osc->frequency.set_value(1000);
    osc->started = true;
    destination->inputs()[0].push_back({ osc, 0 });
    std::vector<float> const out = render(graph, 10, 1);
    double worst = 0;
    for (std::size_t i = 0; i < out.size(); ++i)
        worst = std::max(worst, std::abs(static_cast<double>(out[i]) - std::sin(2 * std::numbers::pi * 1000.0 * static_cast<double>(i) / 48000.0)));
    CHECK(worst < 1e-4);
    // A sawtooth band-limited below the Nyquist frequency stays near
    // full scale (Gibbs's overshoot, nothing aliased beyond it).
    Graph g2(48000);
    auto d2 = std::make_shared<DestinationNode>(g2, 1);
    g2.set_destination(d2);
    auto saw = std::make_shared<OscillatorNode>(g2);
    saw->type = "sawtooth";
    saw->frequency.set_value(441);
    saw->started = true;
    d2->inputs()[0].push_back({ saw, 0 });
    std::vector<float> const s = render(g2, 40, 1);
    float peak = 0;
    for (float v : s)
        peak = std::max(peak, std::abs(v));
    CHECK(peak > 0.95f && peak < 1.2f);
}

void check_ramps()
{
    Graph graph(1000);
    auto destination = std::make_shared<DestinationNode>(graph, 1);
    graph.set_destination(destination);
    auto source = std::make_shared<ConstantSourceNode>(graph);
    source->started = true;
    destination->inputs()[0].push_back({ source, 0 });
    // 0 at t=0, a linear ramp to 1 at t=0.5, then a target curve toward 0.
    source->offset.set_value_at_time(0, 0);
    source->offset.linear_ramp_to(1, 0.5);
    source->offset.set_target_at_time(0, 0.5, 0.1);
    std::vector<float> const out = render(graph, 8, 1);
    CHECK(std::abs(out[250] - 0.5f) < 1e-6f);
    CHECK(std::abs(out[500] - 1.0f) < 1e-6f);
    CHECK(std::abs(static_cast<double>(out[600]) - std::exp(-1.0)) < 1e-5);
    // An exponential ramp: geometric between its ends.
    Graph g2(1000);
    auto d2 = std::make_shared<DestinationNode>(g2, 1);
    g2.set_destination(d2);
    auto s2 = std::make_shared<ConstantSourceNode>(g2);
    s2->started = true;
    d2->inputs()[0].push_back({ s2, 0 });
    s2->offset.set_value_at_time(1, 0);
    s2->offset.exponential_ramp_to(100, 1.0);
    std::vector<float> const e = render(g2, 8, 1);
    CHECK(std::abs(e[500] - 10.0f) < 1e-4f);
    // A value curve: interpolated between its points.
    Graph g3(1000);
    auto d3 = std::make_shared<DestinationNode>(g3, 1);
    g3.set_destination(d3);
    auto s3 = std::make_shared<ConstantSourceNode>(g3);
    s3->started = true;
    d3->inputs()[0].push_back({ s3, 0 });
    CHECK(s3->offset.set_value_curve_at_time({ 0, 1, 0 }, 0, 0.4));
    CHECK(!s3->offset.set_value_curve_at_time({ 0, 1 }, 0.2, 0.4)); // overlaps
    std::vector<float> const c = render(g3, 4, 1);
    CHECK(std::abs(c[100] - 0.5f) < 1e-6f);
    CHECK(std::abs(c[200] - 1.0f) < 1e-6f);
    CHECK(std::abs(c[450] - 0.0f) < 1e-6f);
}

void check_buffer_source()
{
    Graph graph(8000);
    auto destination = std::make_shared<DestinationNode>(graph, 2);
    graph.set_destination(destination);
    auto data = std::make_shared<AudioData>();
    data->sample_rate = 8000;
    data->channels.resize(2);
    for (int i = 0; i < 300; ++i) {
        data->channels[0].push_back(static_cast<float>(i) / 300.0f);
        data->channels[1].push_back(-static_cast<float>(i) / 300.0f);
    }
    auto source = std::make_shared<BufferSourceNode>(graph);
    source->buffer = data;
    int ended = 0;
    source->on_ended = [&ended] { ++ended; };
    source->started = true;
    destination->inputs()[0].push_back({ source, 0 });
    std::vector<float> const out = render(graph, 4);
    bool exact = true;
    for (int i = 0; i < 300; ++i)
        exact = exact && out[static_cast<std::size_t>(2 * i)] == data->channels[0][static_cast<std::size_t>(i)]
            && out[static_cast<std::size_t>(2 * i + 1)] == data->channels[1][static_cast<std::size_t>(i)];
    CHECK(exact);
    CHECK_EQ(out[2 * 300], 0.0f);
    CHECK_EQ(graph.take_notices().size(), std::size_t(1));
}

void check_mixing_and_cycles()
{
    // Stereo into a mono-explicit destination: (L + R) / 2.
    Bus stereo(2);
    stereo[0].fill(1.0f);
    stereo[1].fill(0.5f);
    Bus mono(1);
    mono[0].fill(0.0f);
    mix_into(stereo, mono, Interpretation::Speakers);
    CHECK_EQ(mono[0][0], 0.75f);
    Bus discrete(1);
    discrete[0].fill(0.0f);
    mix_into(stereo, discrete, Interpretation::Discrete);
    CHECK_EQ(discrete[0][0], 1.0f);
    // A gain feeding itself: muted, and the render returns.
    Graph graph(48000);
    auto destination = std::make_shared<DestinationNode>(graph, 1);
    graph.set_destination(destination);
    auto a = std::make_shared<GainNode>(graph);
    auto b = std::make_shared<GainNode>(graph);
    a->inputs()[0].push_back({ b, 0 });
    b->inputs()[0].push_back({ a, 0 });
    destination->inputs()[0].push_back({ a, 0 });
    std::vector<float> const out = render(graph, 2, 1);
    CHECK_EQ(out[5], 0.0f);
    a->inputs()[0].clear(); // breaks the cycle, so the nodes can go
}

}

int main()
{
    check_constant_through_gain();
    check_sine();
    check_ramps();
    check_buffer_source();
    check_mixing_and_cycles();
    return test::report("webaudio");
}
