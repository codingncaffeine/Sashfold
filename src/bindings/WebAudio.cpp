// The Web Audio API's script side (W3C Web Audio API 1.1): the contexts,
// the nodes, AudioParam, AudioBuffer, PeriodicWave and decodeAudioData,
// over the engine in src/media/webaudio (see _plans/WEBAUDIO-DESIGN.md).
//
// A realtime AudioContext renders on a thread of its own into the machine's
// sound device (HostHooks::open_audio for a host that hears it otherwise,
// a test's silent device); with no device it renders against the wall
// clock, so its time still moves. An OfflineAudioContext renders its whole
// length in a task of the page's loop. Every edit a script makes to the
// graph takes the graph's mutex, which the render thread takes for each
// render quantum; what the render tells the page (a source ended) comes
// back as tasks on the page's loop.

#include "bindings/Internal.h"

#include "js/Runtime.h"
#include "media/DecodeAudio.h"
#include "media/Resampler.h"
#include "media/webaudio/Graph.h"
#include "platform/Audio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>

namespace sashfold::bindings {

namespace {

namespace wa = media::webaudio;

// --- The render side, shared with the render thread --------------------------------------

struct ContextCore {
    std::unique_ptr<wa::Graph> graph;
    int channels = 2;
    std::unique_ptr<platform::AudioDevice> device;
    std::thread thread;
    std::mutex mutex; // what follows
    std::condition_variable wake;
    bool running = false;
    bool quit = false;
    // How the render thread reaches the page.
    std::shared_ptr<Agent::RemoteTasks> remote;
    std::weak_ptr<bool> alive;

    void post(std::function<void()> task)
    {
        std::function<void()> waker;
        {
            std::lock_guard const lock(remote->mutex);
            remote->tasks.push_back(std::move(task));
            waker = remote->wake;
        }
        if (waker)
            waker();
    }

    // The render thread: keeps the device about 60 ms ahead (or the wall
    // clock, with no device), and hands the page what the render noticed.
    void run()
    {
        constexpr int ahead = 2880;
        std::vector<float> block;
        auto const began = std::chrono::steady_clock::now();
        std::int64_t const frame_at_start = graph->frame();
        for (;;) {
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [this] { return running || quit; });
                if (quit)
                    return;
            }
            {
                std::lock_guard const lock(graph->mutex());
                for (int q = 0; q < 64; ++q) {
                    if (device) {
                        if (device->writable_frames() < static_cast<std::size_t>(wa::quantum) || device->writable_frames() + ahead < device->writable_frames())
                            break;
                    } else {
                        double const wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
                        if (static_cast<double>(graph->frame() - frame_at_start) > wall * graph->sample_rate() + ahead)
                            break;
                    }
                    block.clear();
                    graph->render_quantum(block, channels);
                    if (device)
                        device->write(block);
                }
            }
            std::vector<std::function<void()>> notices;
            {
                std::lock_guard const lock(graph->mutex());
                notices = graph->take_notices();
            }
            for (auto& told : notices)
                post(std::move(told));
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
    }

    void start_thread()
    {
        if (!thread.joinable())
            thread = std::thread([this] { run(); });
    }

    ~ContextCore()
    {
        {
            std::lock_guard const lock(mutex);
            quit = true;
        }
        wake.notify_all();
        if (thread.joinable())
            thread.join();
    }
};

// --- The objects -------------------------------------------------------------------------

class AudioContextObject final : public EventTargetObject {
public:
    explicit AudioContextObject(js::Object* prototype)
        : EventTargetObject(prototype)
    {
    }
    std::shared_ptr<ContextCore> core;
    bool offline = false;
    std::size_t length = 0; // an offline context's, in frames
    std::string state = "suspended";
    js::Value destination = js::Value::undefined();
    js::Value listener = js::Value::undefined();
    bool rendering_started = false;
    std::vector<std::pair<js::Value, js::Value>> rendering; // startRendering's resolve and reject
    void trace(js::Tracer& tracer) override
    {
        EventTargetObject::trace(tracer);
        tracer.visit(destination);
        tracer.visit(listener);
        for (auto const& [a, b] : rendering) {
            tracer.visit(a);
            tracer.visit(b);
        }
    }
};

enum class NodeKind { Destination,
    Gain,
    BufferSource,
    Oscillator,
    ConstantSource,
    Analyser };

class AudioNodeObject final : public EventTargetObject {
public:
    AudioNodeObject(js::Object* prototype, NodeKind the_kind)
        : EventTargetObject(prototype)
        , kind(the_kind)
    {
    }
    NodeKind kind;
    AudioContextObject* context = nullptr;
    std::shared_ptr<wa::Node> node;
    std::vector<js::Value> params; // in the interface's member order
    js::Value buffer = js::Value::null(); // an AudioBufferSourceNode's
    std::unique_ptr<js::Persistent> playing; // a source kept while it plays
    void trace(js::Tracer& tracer) override
    {
        EventTargetObject::trace(tracer);
        tracer.visit(static_cast<js::Object*>(context));
        for (js::Value const& p : params)
            tracer.visit(p);
        tracer.visit(buffer);
    }
};

class AudioParamObject final : public js::Object {
public:
    explicit AudioParamObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    AudioNodeObject* owner = nullptr;
    wa::Param* param = nullptr;
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(static_cast<js::Object*>(owner));
    }
};

class AudioBufferObject final : public js::Object {
public:
    explicit AudioBufferObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    float sample_rate = 44100;
    std::size_t length = 0;
    std::vector<js::Value> channels; // Float32Arrays
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        for (js::Value const& c : channels)
            tracer.visit(c);
    }
};

class PeriodicWaveObject final : public js::Object {
public:
    explicit PeriodicWaveObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    std::shared_ptr<wa::PeriodicWave const> wave;
};

template<typename T>
std::optional<T*> this_as(js::Interpreter& interp, js::Value const& this_value)
{
    if (this_value.is_object())
        if (auto* found = dynamic_cast<T*>(this_value.as_object()))
            return found;
    return interp.throw_type_error("Illegal invocation");
}

template<typename T>
T* value_as(js::Value const& v)
{
    return v.is_object() ? dynamic_cast<T*>(v.as_object()) : nullptr;
}

js::TypedArrayObject* float_array(js::Value const& v)
{
    auto* array = value_as<js::TypedArrayObject>(v);
    return array && array->element_type() == js::ElementType::Float32 ? array : nullptr;
}

float* float_data(js::TypedArrayObject& array)
{
    if (array.is_out_of_bounds() || !array.buffer())
        return nullptr;
    return reinterpret_cast<float*>(array.buffer()->data() + array.byte_offset());
}

void fire_simple(Realm::Internals& in, js::Object* target, std::string_view type)
{
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(target));
    EventObject* event = in.new_event("Event", type, false, false);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    in.dispatch(*event, target);
}

void set_state(Realm::Internals& in, AudioContextObject& context, std::string state)
{
    if (context.state == state)
        return;
    context.state = std::move(state);
    js::Value const held = js::Value::object(&context);
    auto keep = std::make_shared<js::Persistent>(in.interpreter.heap(), held);
    in.post_task([&in, keep] {
        Realm::Internals::Entry const entry(in);
        fire_simple(in, keep->value().as_object(), "statechange");
    });
}

// The AudioBuffer's channels as the engine plays them (§1.4 "acquire the
// content"): a copy, so the render never reads the script's arrays.
std::shared_ptr<wa::AudioData const> acquire(AudioBufferObject const& buffer)
{
    auto data = std::make_shared<wa::AudioData>();
    data->sample_rate = buffer.sample_rate;
    for (js::Value const& c : buffer.channels) {
        std::vector<float> samples(buffer.length, 0.0f);
        if (auto* array = float_array(c))
            if (float* p = float_data(*array))
                std::memcpy(samples.data(), p, std::min(array->length(), buffer.length) * sizeof(float));
        data->channels.push_back(std::move(samples));
    }
    return data;
}

std::optional<AudioBufferObject*> make_buffer(Realm::Internals& in, std::size_t channels, std::size_t length, float rate)
{
    js::Interpreter& interp = in.interpreter;
    if (channels == 0 || channels > 32)
        return in.throw_dom_exception("NotSupportedError", "The number of channels must be between 1 and 32."), std::nullopt;
    if (length == 0)
        return in.throw_dom_exception("NotSupportedError", "The length must be at least 1."), std::nullopt;
    if (!(rate >= 3000 && rate <= 768000))
        return in.throw_dom_exception("NotSupportedError", "The sample rate must be between 3000 and 768000."), std::nullopt;
    js::Interpreter::Roots const roots(interp);
    auto* buffer = interp.heap().allocate<AudioBufferObject>(in.prototype("AudioBuffer"));
    interp.root(js::Value::object(buffer));
    buffer->sample_rate = rate;
    buffer->length = length;
    for (std::size_t c = 0; c < channels; ++c) {
        std::optional<js::TypedArrayObject*> const array = js::new_typed_array(interp, js::ElementType::Float32, static_cast<double>(length));
        if (!array)
            return std::nullopt;
        buffer->channels.push_back(js::Value::object(*array));
    }
    return buffer;
}

// --- Options and arguments ---------------------------------------------------------------

std::optional<double> number_member(Realm::Internals& in, js::Value const& dictionary, std::string_view name)
{
    if (!dictionary.is_object())
        return std::nullopt;
    std::optional<js::Value> const v = in.interpreter.get(dictionary, name);
    if (!v || v->is_undefined())
        return std::nullopt;
    return in.interpreter.to_number(*v);
}

std::optional<double> finite_number(Realm::Internals& in, js::Value const& value, std::string_view what)
{
    std::optional<double> const n = in.interpreter.to_number(value);
    if (!n)
        return std::nullopt;
    if (!std::isfinite(*n)) {
        in.interpreter.throw_type_error(std::string("The provided value for ") + std::string(what) + " is non-finite.");
        return std::nullopt;
    }
    return n;
}

// --- AudioParam --------------------------------------------------------------------------

js::Value make_param(Realm::Internals& in, AudioNodeObject& owner, wa::Param& param)
{
    auto* made = in.interpreter.heap().allocate<AudioParamObject>(in.prototype("AudioParam"));
    made->owner = &owner;
    made->param = &param;
    return js::Value::object(made);
}

std::mutex& graph_mutex(AudioParamObject const& p) { return p.owner->context->core->graph->mutex(); }

// An automation method: its time (and duration) checked as §1.6.2 has
// them, run under the graph's mutex, `this` returned for chaining.
template<typename F>
Native automate(js::Interpreter& interp, js::Value const& this_value, F&& run)
{
    std::optional<AudioParamObject*> const found = this_as<AudioParamObject>(interp, this_value);
    if (!found)
        return std::nullopt;
    bool ok = false;
    {
        std::lock_guard const lock(graph_mutex(**found));
        ok = run(*(*found)->param);
    }
    if (!ok)
        return internals_of(interp).throw_dom_exception("NotSupportedError", "The automation event overlaps a value curve or is not allowed.");
    return this_value;
}

void install_audio_param(Realm::Internals& in)
{
    js::Object* proto = define_interface(in, "AudioParam", in.prototype("Object"));
    define_getter(
        in, *proto, "value",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<AudioParamObject*> const p = this_as<AudioParamObject>(interp, this_value);
            if (!p)
                return std::nullopt;
            std::lock_guard const lock(graph_mutex(**p));
            return js::Value::number((*p)->param->value());
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<AudioParamObject*> const p = this_as<AudioParamObject>(interp, this_value);
            if (!p)
                return std::nullopt;
            std::optional<double> const v = finite_number(internals_of(interp), js::argument(args, 0), "value");
            if (!v)
                return std::nullopt;
            std::lock_guard const lock(graph_mutex(**p));
            (*p)->param->set_value(static_cast<float>(*v));
            return js::Value::undefined();
        });
    define_getter(in, *proto, "defaultValue", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioParamObject*> const p = this_as<AudioParamObject>(interp, this_value);
        return p ? std::optional(js::Value::number((*p)->param->default_value())) : std::nullopt;
    });
    define_getter(in, *proto, "minValue", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioParamObject*> const p = this_as<AudioParamObject>(interp, this_value);
        return p ? std::optional(js::Value::number((*p)->param->min_value())) : std::nullopt;
    });
    define_getter(in, *proto, "maxValue", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioParamObject*> const p = this_as<AudioParamObject>(interp, this_value);
        return p ? std::optional(js::Value::number((*p)->param->max_value())) : std::nullopt;
    });
    define_getter(
        in, *proto, "automationRate",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<AudioParamObject*> const p = this_as<AudioParamObject>(interp, this_value);
            return p ? std::optional(internals_of(interp).string((*p)->param->audio_rate() ? "a-rate" : "k-rate")) : std::nullopt;
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<AudioParamObject*> const p = this_as<AudioParamObject>(interp, this_value);
            if (!p)
                return std::nullopt;
            std::optional<std::string> const rate = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!rate)
                return std::nullopt;
            if (*rate != "a-rate" && *rate != "k-rate")
                return js::Value::undefined();
            std::lock_guard const lock(graph_mutex(**p));
            (*p)->param->set_audio_rate(*rate == "a-rate");
            return js::Value::undefined();
        });
    auto time_ok = [](js::Interpreter& interp, double t) -> bool {
        if (t < 0) {
            interp.throw_range_error("The time must not be negative.");
            return false;
        }
        return true;
    };
    (void)time_ok;
    define_operation(in.interpreter, *proto, "setValueAtTime", 2, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<double> const v = finite_number(internals, js::argument(args, 0), "value");
        std::optional<double> const t = v ? finite_number(internals, js::argument(args, 1), "startTime") : std::nullopt;
        if (!t)
            return std::nullopt;
        if (*t < 0)
            return interp.throw_range_error("The start time must not be negative.");
        return automate(interp, this_value, [&](wa::Param& p) { return p.set_value_at_time(static_cast<float>(*v), *t); });
    });
    define_operation(in.interpreter, *proto, "linearRampToValueAtTime", 2, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<double> const v = finite_number(internals, js::argument(args, 0), "value");
        std::optional<double> const t = v ? finite_number(internals, js::argument(args, 1), "endTime") : std::nullopt;
        if (!t)
            return std::nullopt;
        if (*t < 0)
            return interp.throw_range_error("The end time must not be negative.");
        return automate(interp, this_value, [&](wa::Param& p) { return p.linear_ramp_to(static_cast<float>(*v), *t); });
    });
    define_operation(in.interpreter, *proto, "exponentialRampToValueAtTime", 2, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<double> const v = finite_number(internals, js::argument(args, 0), "value");
        std::optional<double> const t = v ? finite_number(internals, js::argument(args, 1), "endTime") : std::nullopt;
        if (!t)
            return std::nullopt;
        if (*t < 0)
            return interp.throw_range_error("The end time must not be negative.");
        if (*v == 0)
            return interp.throw_range_error("The value must not be zero.");
        return automate(interp, this_value, [&](wa::Param& p) { return p.exponential_ramp_to(static_cast<float>(*v), *t); });
    });
    define_operation(in.interpreter, *proto, "setTargetAtTime", 3, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<double> const v = finite_number(internals, js::argument(args, 0), "target");
        std::optional<double> const t = v ? finite_number(internals, js::argument(args, 1), "startTime") : std::nullopt;
        std::optional<double> const c = t ? finite_number(internals, js::argument(args, 2), "timeConstant") : std::nullopt;
        if (!c)
            return std::nullopt;
        if (*t < 0 || *c < 0)
            return interp.throw_range_error("The start time and the time constant must not be negative.");
        return automate(interp, this_value, [&](wa::Param& p) { return p.set_target_at_time(static_cast<float>(*v), *t, *c); });
    });
    define_operation(in.interpreter, *proto, "setValueCurveAtTime", 3, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        // A sequence<float>: any iterable of numbers.
        std::vector<float> values;
        js::Value const given = js::argument(args, 0);
        if (auto* array = float_array(given)) {
            if (float* p = float_data(*array))
                values.assign(p, p + array->length());
        } else {
            std::optional<js::Value> const length_value = given.is_object() ? interp.get(given, "length") : std::nullopt;
            if (!length_value)
                return interp.throw_type_error("The values are not a sequence.");
            std::optional<double> const n = interp.to_number(*length_value);
            if (!n)
                return std::nullopt;
            for (std::size_t i = 0; i < static_cast<std::size_t>(std::max(0.0, *n)); ++i) {
                std::optional<js::Value> const item = interp.get(given, std::to_string(i));
                std::optional<double> const v = item ? finite_number(internals, *item, "values") : std::nullopt;
                if (!v)
                    return std::nullopt;
                values.push_back(static_cast<float>(*v));
            }
        }
        std::optional<double> const t = finite_number(internals, js::argument(args, 1), "startTime");
        std::optional<double> const d = t ? finite_number(internals, js::argument(args, 2), "duration") : std::nullopt;
        if (!d)
            return std::nullopt;
        if (*t < 0)
            return interp.throw_range_error("The start time must not be negative.");
        if (*d <= 0)
            return interp.throw_range_error("The duration must be positive.");
        if (values.size() < 2)
            return internals.throw_dom_exception("InvalidStateError", "A value curve needs at least two values.");
        return automate(interp, this_value, [&](wa::Param& p) { return p.set_value_curve_at_time(std::move(values), *t, *d); });
    });
    define_operation(in.interpreter, *proto, "cancelScheduledValues", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<double> const t = finite_number(internals_of(interp), js::argument(args, 0), "cancelTime");
        if (!t)
            return std::nullopt;
        if (*t < 0)
            return interp.throw_range_error("The cancel time must not be negative.");
        return automate(interp, this_value, [&](wa::Param& p) { p.cancel_scheduled_values(*t); return true; });
    });
    define_operation(in.interpreter, *proto, "cancelAndHoldAtTime", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<double> const t = finite_number(internals_of(interp), js::argument(args, 0), "cancelTime");
        if (!t)
            return std::nullopt;
        if (*t < 0)
            return interp.throw_range_error("The cancel time must not be negative.");
        return automate(interp, this_value, [&](wa::Param& p) { p.cancel_and_hold_at_time(*t); return true; });
    });
}

// --- AudioNode -----------------------------------------------------------------------

std::optional<AudioContextObject*> context_argument(Realm::Internals& in, js::Value const& v)
{
    if (auto* context = value_as<AudioContextObject>(v))
        return context;
    return in.interpreter.throw_type_error("The first argument is not a BaseAudioContext.");
}

AudioNodeObject* make_node(Realm::Internals& in, AudioContextObject& context, NodeKind kind, std::string_view interface)
{
    js::Interpreter& interp = in.interpreter;
    auto* made = interp.heap().allocate<AudioNodeObject>(in.prototype(interface), kind);
    made->context = &context;
    wa::Graph& graph = *context.core->graph;
    js::Interpreter::Roots const roots(interp);
    interp.root(js::Value::object(made));
    std::lock_guard const lock(graph.mutex());
    switch (kind) {
    case NodeKind::Destination:
        made->node = std::make_shared<wa::DestinationNode>(graph, context.core->channels);
        break;
    case NodeKind::Gain: {
        auto node = std::make_shared<wa::GainNode>(graph);
        made->params = { make_param(in, *made, node->gain) };
        made->node = node;
        break;
    }
    case NodeKind::BufferSource: {
        auto node = std::make_shared<wa::BufferSourceNode>(graph);
        made->params = { make_param(in, *made, node->playback_rate), make_param(in, *made, node->detune) };
        made->node = node;
        break;
    }
    case NodeKind::Oscillator: {
        auto node = std::make_shared<wa::OscillatorNode>(graph);
        made->params = { make_param(in, *made, node->frequency), make_param(in, *made, node->detune) };
        made->node = node;
        break;
    }
    case NodeKind::ConstantSource: {
        auto node = std::make_shared<wa::ConstantSourceNode>(graph);
        made->params = { make_param(in, *made, node->offset) };
        made->node = node;
        break;
    }
    case NodeKind::Analyser: {
        auto node = std::make_shared<wa::AnalyserNode>(graph);
        made->node = node;
        graph.add_pulled_alone(node);
        break;
    }
    }
    graph.add_node(made->node);
    return made;
}

// The AudioNodeOptions every node takes (§1.5.1): channelCount,
// channelCountMode, channelInterpretation, under the node's own limits.
bool apply_node_options(Realm::Internals& in, AudioNodeObject& node, js::Value const& options)
{
    if (!options.is_object())
        return true;
    js::Interpreter& interp = in.interpreter;
    wa::Node& n = *node.node;
    if (std::optional<double> const count = number_member(in, options, "channelCount")) {
        if (*count < 1 || *count > 32) {
            in.throw_dom_exception("NotSupportedError", "The channel count must be between 1 and 32.");
            return false;
        }
        n.channel_count = static_cast<int>(*count);
    }
    if (std::optional<js::Value> const mode = interp.get(options, "channelCountMode"); mode && !mode->is_undefined()) {
        std::optional<std::string> const text = in.to_utf8(*mode);
        if (!text)
            return false;
        if (*text == "max")
            n.count_mode = wa::CountMode::Max;
        else if (*text == "clamped-max")
            n.count_mode = wa::CountMode::ClampedMax;
        else if (*text == "explicit")
            n.count_mode = wa::CountMode::Explicit;
        else {
            interp.throw_type_error("The channel count mode is not one of the enumeration's values.");
            return false;
        }
    }
    if (std::optional<js::Value> const interp_value = interp.get(options, "channelInterpretation"); interp_value && !interp_value->is_undefined()) {
        std::optional<std::string> const text = in.to_utf8(*interp_value);
        if (!text)
            return false;
        if (*text == "speakers")
            n.interpretation = wa::Interpretation::Speakers;
        else if (*text == "discrete")
            n.interpretation = wa::Interpretation::Discrete;
        else {
            interp.throw_type_error("The channel interpretation is not one of the enumeration's values.");
            return false;
        }
    }
    return true;
}

// A param's initial value from a node's options dictionary.
bool apply_param_option(Realm::Internals& in, AudioNodeObject& node, js::Value const& options, std::string_view name, std::size_t index)
{
    std::optional<double> const v = number_member(in, options, name);
    if (in.interpreter.has_exception())
        return false;
    if (v) {
        if (!std::isfinite(*v)) {
            in.interpreter.throw_type_error("The value is non-finite.");
            return false;
        }
        auto* p = value_as<AudioParamObject>(node.params[index]);
        std::lock_guard const lock(node.context->core->graph->mutex());
        p->param->set_value(static_cast<float>(*v));
    }
    return true;
}

void install_audio_node(Realm::Internals& in)
{
    js::Object* proto = define_interface(in, "AudioNode", in.prototype("EventTarget"));
    define_getter(in, *proto, "context", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
        return n ? std::optional(js::Value::object((*n)->context)) : std::nullopt;
    });
    define_getter(in, *proto, "numberOfInputs", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
        return n ? std::optional(js::Value::number((*n)->node->number_of_inputs())) : std::nullopt;
    });
    define_getter(in, *proto, "numberOfOutputs", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
        return n ? std::optional(js::Value::number((*n)->node->number_of_outputs())) : std::nullopt;
    });
    define_getter(
        in, *proto, "channelCount",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            return n ? std::optional(js::Value::number((*n)->node->channel_count)) : std::nullopt;
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            if (!n)
                return std::nullopt;
            std::optional<double> const v = interp.to_number(js::argument(args, 0));
            if (!v)
                return std::nullopt;
            int const limit = (*n)->kind == NodeKind::Destination ? (*n)->context->core->channels : 32;
            if (*v < 1 || *v > limit)
                return internals.throw_dom_exception((*n)->kind == NodeKind::Destination ? "IndexSizeError" : "NotSupportedError",
                    "The channel count is outside what the node takes.");
            std::lock_guard const lock((*n)->context->core->graph->mutex());
            (*n)->node->channel_count = static_cast<int>(*v);
            return js::Value::undefined();
        });
    define_getter(
        in, *proto, "channelCountMode",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            if (!n)
                return std::nullopt;
            wa::CountMode const m = (*n)->node->count_mode;
            return internals_of(interp).string(m == wa::CountMode::Max ? "max" : m == wa::CountMode::ClampedMax ? "clamped-max" : "explicit");
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            if (!n)
                return std::nullopt;
            std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            std::lock_guard const lock((*n)->context->core->graph->mutex());
            if (*text == "max")
                (*n)->node->count_mode = wa::CountMode::Max;
            else if (*text == "clamped-max")
                (*n)->node->count_mode = wa::CountMode::ClampedMax;
            else if (*text == "explicit")
                (*n)->node->count_mode = wa::CountMode::Explicit;
            return js::Value::undefined();
        });
    define_getter(
        in, *proto, "channelInterpretation",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            if (!n)
                return std::nullopt;
            return internals_of(interp).string((*n)->node->interpretation == wa::Interpretation::Speakers ? "speakers" : "discrete");
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            if (!n)
                return std::nullopt;
            std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            std::lock_guard const lock((*n)->context->core->graph->mutex());
            if (*text == "speakers")
                (*n)->node->interpretation = wa::Interpretation::Speakers;
            else if (*text == "discrete")
                (*n)->node->interpretation = wa::Interpretation::Discrete;
            return js::Value::undefined();
        });
    // connect(destination, output, input) to a node, or (destination,
    // output) to a param (§1.5.2.1): the destination node returned, for chains.
    define_operation(in.interpreter, *proto, "connect", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
        if (!n)
            return std::nullopt;
        AudioNodeObject& from = **n;
        js::Value const target = js::argument(args, 0);
        std::optional<double> const output = args.size() > 1 ? interp.to_number(args[1]) : std::optional<double>(0);
        if (!output)
            return std::nullopt;
        if (*output < 0 || *output >= from.node->number_of_outputs())
            return internals.throw_dom_exception("IndexSizeError", "The output index is out of range.");
        if (auto* param = value_as<AudioParamObject>(target)) {
            if (param->owner->context != from.context)
                return internals.throw_dom_exception("InvalidAccessError", "The param belongs to another context.");
            std::lock_guard const lock(from.context->core->graph->mutex());
            auto& inputs = param->param->inputs;
            std::pair<std::shared_ptr<wa::Node>, int> const link { from.node, static_cast<int>(*output) };
            if (std::find(inputs.begin(), inputs.end(), link) == inputs.end())
                inputs.push_back(link);
            return js::Value::undefined();
        }
        auto* to = value_as<AudioNodeObject>(target);
        if (!to)
            return interp.throw_type_error("The destination is neither an AudioNode nor an AudioParam.");
        if (to->context != from.context)
            return internals.throw_dom_exception("InvalidAccessError", "The node belongs to another context.");
        std::optional<double> const input = args.size() > 2 ? interp.to_number(args[2]) : std::optional<double>(0);
        if (!input)
            return std::nullopt;
        if (*input < 0 || *input >= to->node->number_of_inputs())
            return internals.throw_dom_exception("IndexSizeError", "The input index is out of range.");
        std::lock_guard const lock(from.context->core->graph->mutex());
        auto& connections = to->node->inputs()[static_cast<std::size_t>(*input)];
        bool const already = std::any_of(connections.begin(), connections.end(), [&](wa::Node::Connection const& c) {
            return c.from == from.node && c.output == static_cast<int>(*output);
        });
        if (!already)
            connections.push_back({ from.node, static_cast<int>(*output) });
        return target;
    });
    // disconnect(): every connection out; (output); (destination[, output[, input]]).
    define_operation(in.interpreter, *proto, "disconnect", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
        if (!n)
            return std::nullopt;
        AudioNodeObject& from = **n;
        std::optional<int> output;
        js::Value target = js::Value::undefined();
        std::optional<int> input;
        if (!args.empty() && args[0].is_object()) {
            target = args[0];
            if (args.size() > 1) {
                std::optional<double> const o = interp.to_number(args[1]);
                if (!o)
                    return std::nullopt;
                if (*o < 0 || *o >= from.node->number_of_outputs())
                    return internals.throw_dom_exception("IndexSizeError", "The output index is out of range.");
                output = static_cast<int>(*o);
            }
            if (args.size() > 2) {
                std::optional<double> const i = interp.to_number(args[2]);
                if (!i)
                    return std::nullopt;
                input = static_cast<int>(*i);
            }
        } else if (!args.empty() && !args[0].is_undefined()) {
            std::optional<double> const o = interp.to_number(args[0]);
            if (!o)
                return std::nullopt;
            if (*o < 0 || *o >= from.node->number_of_outputs())
                return internals.throw_dom_exception("IndexSizeError", "The output index is out of range.");
            output = static_cast<int>(*o);
        }
        std::lock_guard const lock(from.context->core->graph->mutex());
        bool removed = false;
        auto matches = [&](wa::Node::Connection const& c) { return c.from == from.node && (!output || c.output == *output); };
        // Every node of the context that could hold a connection from this
        // one: those the script holds wrappers of are not all known here,
        // so connections are found from the target side when one is named,
        // and from a walk of what the graph renders otherwise.
        if (auto* to = value_as<AudioNodeObject>(target)) {
            if (input && (*input < 0 || *input >= to->node->number_of_inputs()))
                return internals.throw_dom_exception("IndexSizeError", "The input index is out of range.");
            for (int i = 0; i < to->node->number_of_inputs(); ++i) {
                if (input && i != *input)
                    continue;
                auto& c = to->node->inputs()[static_cast<std::size_t>(i)];
                std::size_t const before = c.size();
                std::erase_if(c, matches);
                removed = removed || c.size() != before;
            }
            if (!removed)
                return internals.throw_dom_exception("InvalidAccessError", "The node is not connected to that destination.");
            return js::Value::undefined();
        }
        if (auto* param = value_as<AudioParamObject>(target)) {
            std::size_t const before = param->param->inputs.size();
            std::erase_if(param->param->inputs, [&](auto const& link) { return link.first == from.node && (!output || link.second == *output); });
            if (param->param->inputs.size() == before)
                return internals.throw_dom_exception("InvalidAccessError", "The node is not connected to that param.");
            return js::Value::undefined();
        }
        // No destination: every connection out of the node, everywhere.
        for (std::shared_ptr<wa::Node> const& node : from.context->core->graph->known_nodes()) {
            for (auto& c : node->inputs())
                std::erase_if(c, matches);
            for (wa::Param* p : node->params())
                std::erase_if(p->inputs, [&](auto const& link) { return link.first == from.node && (!output || link.second == *output); });
        }
        return js::Value::undefined();
    });
}

// --- The nodes' own interfaces -------------------------------------------------------------

template<NodeKind kind>
Native construct_node(js::Interpreter& interp, Args args, std::string_view interface)
{
    Realm::Internals& in = internals_of(interp);
    std::optional<AudioContextObject*> const context = context_argument(in, js::argument(args, 0));
    if (!context)
        return std::nullopt;
    AudioNodeObject* node = make_node(in, **context, kind, interface);
    js::Interpreter::Roots const roots(interp);
    interp.root(js::Value::object(node));
    js::Value const options = js::argument(args, 1);
    if (!apply_node_options(in, *node, options))
        return std::nullopt;
    return js::Value::object(node);
}

AudioNodeObject* node_of(js::Value const& v) { return value_as<AudioNodeObject>(v); }

void define_param_getter(Realm::Internals& in, js::Object& proto, std::string_view name, std::size_t index)
{
    struct Getter {
        static Native get(js::Interpreter& interp, js::Value const& this_value, std::size_t i)
        {
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            if (!n)
                return std::nullopt;
            return i < (*n)->params.size() ? (*n)->params[i] : js::Value::undefined();
        }
    };
    define_getter(in, proto, name, [index](js::Interpreter& interp, js::Value const& this_value, Args) -> Native { return Getter::get(interp, this_value, index); });
}

void install_scheduled_source(Realm::Internals& in, js::Object& proto)
{
    // start(when) — and for a buffer source, (when, offset, duration).
    define_operation(in.interpreter, proto, "start", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<AudioNodeObject*> const found = this_as<AudioNodeObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        AudioNodeObject& node = **found;
        auto* source = static_cast<wa::ScheduledSource*>(node.node.get());
        std::optional<double> const when = args.empty() || args[0].is_undefined() ? std::optional<double>(0) : finite_number(internals, args[0], "when");
        if (!when)
            return std::nullopt;
        if (*when < 0)
            return interp.throw_range_error("The start time must not be negative.");
        std::optional<double> offset, duration;
        if (node.kind == NodeKind::BufferSource) {
            if (args.size() > 1 && !args[1].is_undefined()) {
                offset = finite_number(internals, args[1], "offset");
                if (!offset)
                    return std::nullopt;
                if (*offset < 0)
                    return interp.throw_range_error("The offset must not be negative.");
            }
            if (args.size() > 2 && !args[2].is_undefined()) {
                duration = finite_number(internals, args[2], "duration");
                if (!duration)
                    return std::nullopt;
                if (*duration < 0)
                    return interp.throw_range_error("The duration must not be negative.");
            }
        }
        std::lock_guard const lock(node.context->core->graph->mutex());
        if (source->started)
            return internals.throw_dom_exception("InvalidStateError", "The source has already been started.");
        source->started = true;
        source->start_time = *when;
        if (node.kind == NodeKind::BufferSource) {
            auto* b = static_cast<wa::BufferSourceNode*>(source);
            b->offset = offset.value_or(0);
            b->duration = duration;
        }
        // Kept, and told of its end, while it plays (§1.5 "actively processing").
        node.playing = std::make_unique<js::Persistent>(interp.heap(), this_value);
        Realm::Internals* in_ptr = &internals;
        auto held = std::make_shared<js::Persistent>(interp.heap(), this_value);
        std::weak_ptr<bool> const alive = internals.alive;
        source->on_ended = [in_ptr, held, alive] {
            if (alive.expired())
                return;
            Realm::Internals& i = *in_ptr;
            Realm::Internals::Entry const entry(i);
            auto* n = value_as<AudioNodeObject>(held->value());
            if (!n)
                return;
            fire_simple(i, n, "ended");
            n->playing.reset();
        };
        return js::Value::undefined();
    });
    define_operation(in.interpreter, proto, "stop", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<AudioNodeObject*> const found = this_as<AudioNodeObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        AudioNodeObject& node = **found;
        auto* source = static_cast<wa::ScheduledSource*>(node.node.get());
        std::optional<double> const when = args.empty() || args[0].is_undefined() ? std::optional<double>(0) : finite_number(internals, args[0], "when");
        if (!when)
            return std::nullopt;
        if (*when < 0)
            return interp.throw_range_error("The stop time must not be negative.");
        std::lock_guard const lock(node.context->core->graph->mutex());
        if (!source->started)
            return internals.throw_dom_exception("InvalidStateError", "The source has not been started.");
        source->stop_time = *when;
        return js::Value::undefined();
    });
    static constexpr std::string_view handlers[] = { "ended" };
    define_event_handlers(in, proto, handlers);
}

void install_audio_nodes(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    {
        js::Object* proto = define_interface(in, "AudioDestinationNode", in.prototype("AudioNode"));
        define_getter(in, *proto, "maxChannelCount", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            return n ? std::optional(js::Value::number((*n)->context->core->channels)) : std::nullopt;
        });
    }
    {
        js::Object* proto = define_interface(in, "GainNode", in.prototype("AudioNode"),
            [](js::Interpreter& interp, Args args, js::Object*) -> Native {
                Native made = construct_node<NodeKind::Gain>(interp, args, "GainNode");
                if (made && !apply_param_option(internals_of(interp), *node_of(*made), js::argument(args, 1), "gain", 0))
                    return std::nullopt;
                return made;
            },
            1);
        define_param_getter(in, *proto, "gain", 0);
    }
    {
        js::Object* proto = define_interface(in, "AudioScheduledSourceNode", in.prototype("AudioNode"));
        install_scheduled_source(in, *proto);
    }
    {
        js::Object* proto = define_interface(in, "ConstantSourceNode", in.prototype("AudioScheduledSourceNode"),
            [](js::Interpreter& interp, Args args, js::Object*) -> Native {
                Native made = construct_node<NodeKind::ConstantSource>(interp, args, "ConstantSourceNode");
                if (made && !apply_param_option(internals_of(interp), *node_of(*made), js::argument(args, 1), "offset", 0))
                    return std::nullopt;
                return made;
            },
            1);
        define_param_getter(in, *proto, "offset", 0);
    }
    {
        js::Object* proto = define_interface(in, "OscillatorNode", in.prototype("AudioScheduledSourceNode"),
            [](js::Interpreter& interp, Args args, js::Object*) -> Native {
                Realm::Internals& internals = internals_of(interp);
                Native made = construct_node<NodeKind::Oscillator>(interp, args, "OscillatorNode");
                if (!made)
                    return std::nullopt;
                AudioNodeObject& node = *node_of(*made);
                js::Value const options = js::argument(args, 1);
                if (!apply_param_option(internals, node, options, "frequency", 0) || !apply_param_option(internals, node, options, "detune", 1))
                    return std::nullopt;
                if (options.is_object()) {
                    std::optional<js::Value> const type = interp.get(options, "type");
                    std::optional<js::Value> const wave = interp.get(options, "periodicWave");
                    if (!type || !wave)
                        return std::nullopt;
                    auto* osc = static_cast<wa::OscillatorNode*>(node.node.get());
                    if (auto* w = value_as<PeriodicWaveObject>(*wave)) {
                        osc->wave = w->wave;
                        osc->type = "custom";
                    } else if (!type->is_undefined()) {
                        std::optional<std::string> const t = internals.to_utf8(*type);
                        if (!t)
                            return std::nullopt;
                        if (*t == "custom")
                            return internals.throw_dom_exception("InvalidStateError", "A custom oscillator needs a periodicWave.");
                        if (*t != "sine" && *t != "square" && *t != "sawtooth" && *t != "triangle")
                            return interp.throw_type_error("The type is not one of the enumeration's values.");
                        osc->type = *t;
                    }
                }
                return made;
            },
            1);
        define_param_getter(in, *proto, "frequency", 0);
        define_param_getter(in, *proto, "detune", 1);
        define_getter(
            in, *proto, "type",
            [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                return n ? std::optional(internals_of(interp).string(static_cast<wa::OscillatorNode*>((*n)->node.get())->type)) : std::nullopt;
            },
            [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                Realm::Internals& internals = internals_of(interp);
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                if (!n)
                    return std::nullopt;
                std::optional<std::string> const t = internals.to_utf8(js::argument(args, 0));
                if (!t)
                    return std::nullopt;
                if (*t == "custom")
                    return internals.throw_dom_exception("InvalidStateError", "Use setPeriodicWave for a custom shape.");
                if (*t != "sine" && *t != "square" && *t != "sawtooth" && *t != "triangle")
                    return js::Value::undefined();
                auto* osc = static_cast<wa::OscillatorNode*>((*n)->node.get());
                std::lock_guard const lock((*n)->context->core->graph->mutex());
                osc->type = *t;
                osc->wave.reset();
                return js::Value::undefined();
            });
        define_operation(interpreter, *proto, "setPeriodicWave", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            if (!n)
                return std::nullopt;
            auto* w = value_as<PeriodicWaveObject>(js::argument(args, 0));
            if (!w)
                return interp.throw_type_error("The argument is not a PeriodicWave.");
            auto* osc = static_cast<wa::OscillatorNode*>((*n)->node.get());
            std::lock_guard const lock((*n)->context->core->graph->mutex());
            osc->wave = w->wave;
            osc->type = "custom";
            return js::Value::undefined();
        });
    }
    {
        js::Object* proto = define_interface(in, "AudioBufferSourceNode", in.prototype("AudioScheduledSourceNode"),
            [](js::Interpreter& interp, Args args, js::Object*) -> Native {
                Realm::Internals& internals = internals_of(interp);
                Native made = construct_node<NodeKind::BufferSource>(interp, args, "AudioBufferSourceNode");
                if (!made)
                    return std::nullopt;
                AudioNodeObject& node = *node_of(*made);
                js::Value const options = js::argument(args, 1);
                if (!apply_param_option(internals, node, options, "playbackRate", 0) || !apply_param_option(internals, node, options, "detune", 1))
                    return std::nullopt;
                if (options.is_object()) {
                    auto* b = static_cast<wa::BufferSourceNode*>(node.node.get());
                    std::optional<js::Value> const buffer = interp.get(options, "buffer");
                    if (!buffer)
                        return std::nullopt;
                    if (auto* data = value_as<AudioBufferObject>(*buffer)) {
                        node.buffer = *buffer;
                        std::lock_guard const lock(node.context->core->graph->mutex());
                        b->buffer = acquire(*data);
                    }
                    std::optional<js::Value> const loop = interp.get(options, "loop");
                    if (!loop)
                        return std::nullopt;
                    std::optional<double> const ls = number_member(internals, options, "loopStart");
                    std::optional<double> const le = number_member(internals, options, "loopEnd");
                    std::lock_guard const lock(node.context->core->graph->mutex());
                    b->loop = js::Interpreter::to_boolean(*loop);
                    b->loop_start = ls.value_or(0);
                    b->loop_end = le.value_or(0);
                }
                return made;
            },
            1);
        define_param_getter(in, *proto, "playbackRate", 0);
        define_param_getter(in, *proto, "detune", 1);
        define_getter(
            in, *proto, "buffer",
            [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                return n ? std::optional((*n)->buffer) : std::nullopt;
            },
            [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                Realm::Internals& internals = internals_of(interp);
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                if (!n)
                    return std::nullopt;
                js::Value const given = js::argument(args, 0);
                auto* data = value_as<AudioBufferObject>(given);
                if (!data && !given.is_null())
                    return interp.throw_type_error("The buffer is not an AudioBuffer.");
                // Set once (§1.9.3: a buffer set again after one throws).
                if (data && !(*n)->buffer.is_null())
                    return internals.throw_dom_exception("InvalidStateError", "The buffer has already been set.");
                (*n)->buffer = given;
                auto* b = static_cast<wa::BufferSourceNode*>((*n)->node.get());
                std::lock_guard const lock((*n)->context->core->graph->mutex());
                b->buffer = data ? acquire(*data) : nullptr;
                return js::Value::undefined();
            });
        struct LoopField {
            char const* name;
            int which;
        };
        define_getter(
            in, *proto, "loop",
            [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                return n ? std::optional(js::Value::boolean(static_cast<wa::BufferSourceNode*>((*n)->node.get())->loop)) : std::nullopt;
            },
            [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                if (!n)
                    return std::nullopt;
                std::lock_guard const lock((*n)->context->core->graph->mutex());
                static_cast<wa::BufferSourceNode*>((*n)->node.get())->loop = js::Interpreter::to_boolean(js::argument(args, 0));
                return js::Value::undefined();
            });
        for (int which = 0; which < 2; ++which) {
            define_getter(
                in, *proto, which == 0 ? "loopStart" : "loopEnd",
                [which](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                    std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                    if (!n)
                        return std::nullopt;
                    auto* b = static_cast<wa::BufferSourceNode*>((*n)->node.get());
                    return js::Value::number(which == 0 ? b->loop_start : b->loop_end);
                },
                [which](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                    std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                    if (!n)
                        return std::nullopt;
                    std::optional<double> const v = finite_number(internals_of(interp), js::argument(args, 0), "loop point");
                    if (!v)
                        return std::nullopt;
                    auto* b = static_cast<wa::BufferSourceNode*>((*n)->node.get());
                    std::lock_guard const lock((*n)->context->core->graph->mutex());
                    (which == 0 ? b->loop_start : b->loop_end) = *v;
                    return js::Value::undefined();
                });
        }
    }
    {
        js::Object* proto = define_interface(in, "AnalyserNode", in.prototype("AudioNode"),
            [](js::Interpreter& interp, Args args, js::Object*) -> Native {
                Realm::Internals& internals = internals_of(interp);
                Native made = construct_node<NodeKind::Analyser>(interp, args, "AnalyserNode");
                if (!made)
                    return std::nullopt;
                AudioNodeObject& node = *node_of(*made);
                js::Value const options = js::argument(args, 1);
                auto* a = static_cast<wa::AnalyserNode*>(node.node.get());
                if (std::optional<double> const fft = number_member(internals, options, "fftSize")) {
                    int const n = static_cast<int>(*fft);
                    if (n < 32 || n > 32768 || (n & (n - 1)) != 0)
                        return internals.throw_dom_exception("IndexSizeError", "The FFT size must be a power of two from 32 to 32768.");
                    a->fft_size = n;
                }
                std::optional<double> const lo = number_member(internals, options, "minDecibels");
                std::optional<double> const hi = number_member(internals, options, "maxDecibels");
                if (lo)
                    a->min_decibels = *lo;
                if (hi)
                    a->max_decibels = *hi;
                if (a->min_decibels >= a->max_decibels)
                    return internals.throw_dom_exception("IndexSizeError", "minDecibels must be below maxDecibels.");
                if (std::optional<double> const s = number_member(internals, options, "smoothingTimeConstant")) {
                    if (*s < 0 || *s > 1)
                        return internals.throw_dom_exception("IndexSizeError", "The smoothing must be between 0 and 1.");
                    a->smoothing = *s;
                }
                return made;
            },
            1);
        auto analyser = [](js::Interpreter& interp, js::Value const& this_value) -> std::optional<std::pair<AudioNodeObject*, wa::AnalyserNode*>> {
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            if (!n)
                return std::nullopt;
            return std::pair { *n, static_cast<wa::AnalyserNode*>((*n)->node.get()) };
        };
        (void)analyser;
        define_getter(
            in, *proto, "fftSize",
            [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                return n ? std::optional(js::Value::number(static_cast<wa::AnalyserNode*>((*n)->node.get())->fft_size)) : std::nullopt;
            },
            [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                Realm::Internals& internals = internals_of(interp);
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                if (!n)
                    return std::nullopt;
                std::optional<double> const v = interp.to_number(js::argument(args, 0));
                if (!v)
                    return std::nullopt;
                auto const size = static_cast<long long>(*v);
                if (size < 32 || size > 32768 || (size & (size - 1)) != 0)
                    return internals.throw_dom_exception("IndexSizeError", "The FFT size must be a power of two from 32 to 32768.");
                std::lock_guard const lock((*n)->context->core->graph->mutex());
                static_cast<wa::AnalyserNode*>((*n)->node.get())->fft_size = static_cast<int>(size);
                return js::Value::undefined();
            });
        define_getter(in, *proto, "frequencyBinCount", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            return n ? std::optional(js::Value::number(static_cast<wa::AnalyserNode*>((*n)->node.get())->fft_size / 2)) : std::nullopt;
        });
        for (int which = 0; which < 3; ++which) {
            static constexpr char const* names[] = { "minDecibels", "maxDecibels", "smoothingTimeConstant" };
            define_getter(
                in, *proto, names[which],
                [which](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                    std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                    if (!n)
                        return std::nullopt;
                    auto* a = static_cast<wa::AnalyserNode*>((*n)->node.get());
                    return js::Value::number(which == 0 ? a->min_decibels : which == 1 ? a->max_decibels : a->smoothing);
                },
                [which](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                    Realm::Internals& internals = internals_of(interp);
                    std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                    if (!n)
                        return std::nullopt;
                    std::optional<double> const v = finite_number(internals, js::argument(args, 0), names[which]);
                    if (!v)
                        return std::nullopt;
                    auto* a = static_cast<wa::AnalyserNode*>((*n)->node.get());
                    std::lock_guard const lock((*n)->context->core->graph->mutex());
                    if (which == 0) {
                        if (*v >= a->max_decibels)
                            return internals.throw_dom_exception("IndexSizeError", "minDecibels must be below maxDecibels.");
                        a->min_decibels = *v;
                    } else if (which == 1) {
                        if (*v <= a->min_decibels)
                            return internals.throw_dom_exception("IndexSizeError", "maxDecibels must be above minDecibels.");
                        a->max_decibels = *v;
                    } else {
                        if (*v < 0 || *v > 1)
                            return internals.throw_dom_exception("IndexSizeError", "The smoothing must be between 0 and 1.");
                        a->smoothing = *v;
                    }
                    return js::Value::undefined();
                });
        }
        // get{Float,Byte}{Frequency,TimeDomain}Data (§1.8.4): as many values
        // as fit the array, from the start.
        for (int which = 0; which < 4; ++which) {
            static constexpr char const* names[] = { "getFloatFrequencyData", "getByteFrequencyData", "getFloatTimeDomainData", "getByteTimeDomainData" };
            define_operation(interpreter, *proto, names[which], 1, [which](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                if (!n)
                    return std::nullopt;
                auto* array = value_as<js::TypedArrayObject>(js::argument(args, 0));
                bool const floats = which == 0 || which == 2;
                if (!array || array->element_type() != (floats ? js::ElementType::Float32 : js::ElementType::Uint8))
                    return interp.throw_type_error(floats ? "The argument is not a Float32Array." : "The argument is not a Uint8Array.");
                if (array->is_out_of_bounds() || !array->buffer())
                    return js::Value::undefined();
                auto* a = static_cast<wa::AnalyserNode*>((*n)->node.get());
                std::vector<float> values;
                double lo = 0, hi = 0;
                {
                    std::lock_guard const lock((*n)->context->core->graph->mutex());
                    values = which < 2 ? a->frequency_data() : a->recent();
                    lo = a->min_decibels;
                    hi = a->max_decibels;
                }
                std::size_t const count = std::min(values.size(), array->length());
                std::uint8_t* const base = array->buffer()->data() + array->byte_offset();
                for (std::size_t i = 0; i < count; ++i) {
                    float const v = values[i];
                    if (floats) {
                        std::memcpy(base + i * 4, &v, 4);
                    } else if (which == 1) {
                        double const scaled = 255.0 / (hi - lo) * (static_cast<double>(v) - lo);
                        base[i] = static_cast<std::uint8_t>(std::clamp(std::floor(std::isfinite(scaled) ? scaled : 0.0), 0.0, 255.0));
                    } else {
                        base[i] = static_cast<std::uint8_t>(std::clamp(std::floor(128.0 * (1.0 + static_cast<double>(v))), 0.0, 255.0));
                    }
                }
                return js::Value::undefined();
            });
        }
    }
}

// --- AudioBuffer and PeriodicWave ------------------------------------------------------------

// A PeriodicWave from its coefficients (§1.27.1): each a sequence of
// numbers or absent, the two the same length, at least two of each; a
// sine when neither is given.
Native make_periodic_wave(Realm::Internals& in, js::Value const& real_value, js::Value const& imag_value, bool normalize)
{
    js::Interpreter& interp = in.interpreter;
    std::vector<float> real, imag;
    auto read = [&](js::Value const& v, std::vector<float>& into) -> bool {
        if (v.is_undefined())
            return true;
        std::optional<js::Value> const length = v.is_object() ? interp.get(v, "length") : std::nullopt;
        std::optional<double> const n = length ? interp.to_number(*length) : std::nullopt;
        if (!n) {
            if (!interp.has_exception())
                interp.throw_type_error("The coefficients are not a sequence.");
            return false;
        }
        for (std::size_t i = 0; i < static_cast<std::size_t>(std::max(0.0, *n)); ++i) {
            std::optional<js::Value> const item = interp.get(v, std::to_string(i));
            std::optional<double> const x = item ? interp.to_number(*item) : std::nullopt;
            if (!x)
                return false;
            into.push_back(static_cast<float>(*x));
        }
        return true;
    };
    if (!read(real_value, real) || !read(imag_value, imag))
        return std::nullopt;
    if (!real_value.is_undefined() && !imag_value.is_undefined() && real.size() != imag.size())
        return in.throw_dom_exception("IndexSizeError", "real and imag must be the same length.");
    if ((!real_value.is_undefined() && real.size() < 2) || (!imag_value.is_undefined() && imag.size() < 2))
        return in.throw_dom_exception("IndexSizeError", "A PeriodicWave needs at least two coefficients.");
    if (real_value.is_undefined() && imag_value.is_undefined()) {
        real = { 0, 0 };
        imag = { 0, 1 };
    }
    if (real.empty())
        real.assign(imag.size(), 0.0f);
    if (imag.empty())
        imag.assign(real.size(), 0.0f);
    auto* made = interp.heap().allocate<PeriodicWaveObject>(in.prototype("PeriodicWave"));
    made->wave = std::make_shared<wa::PeriodicWave const>(std::move(real), std::move(imag), normalize);
    return js::Value::object(made);
}


void install_buffers(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* proto = define_interface(in, "AudioBuffer", in.prototype("Object"),
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            js::Value const options = js::argument(args, 0);
            if (!options.is_object())
                return interp.throw_type_error("AudioBuffer needs an options dictionary.");
            std::optional<double> const length = number_member(internals, options, "length");
            std::optional<double> const rate = number_member(internals, options, "sampleRate");
            std::optional<double> const channels = number_member(internals, options, "numberOfChannels");
            if (interp.has_exception())
                return std::nullopt;
            if (!length || !rate)
                return interp.throw_type_error("length and sampleRate are required.");
            std::optional<AudioBufferObject*> const made
                = make_buffer(internals, static_cast<std::size_t>(channels.value_or(1)), static_cast<std::size_t>(std::max(0.0, *length)), static_cast<float>(*rate));
            if (!made)
                return std::nullopt;
            return js::Value::object(*made);
        },
        1);
    define_getter(in, *proto, "sampleRate", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioBufferObject*> const b = this_as<AudioBufferObject>(interp, this_value);
        return b ? std::optional(js::Value::number((*b)->sample_rate)) : std::nullopt;
    });
    define_getter(in, *proto, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioBufferObject*> const b = this_as<AudioBufferObject>(interp, this_value);
        return b ? std::optional(js::Value::number(static_cast<double>((*b)->length))) : std::nullopt;
    });
    define_getter(in, *proto, "duration", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioBufferObject*> const b = this_as<AudioBufferObject>(interp, this_value);
        return b ? std::optional(js::Value::number(static_cast<double>((*b)->length) / static_cast<double>((*b)->sample_rate))) : std::nullopt;
    });
    define_getter(in, *proto, "numberOfChannels", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioBufferObject*> const b = this_as<AudioBufferObject>(interp, this_value);
        return b ? std::optional(js::Value::number(static_cast<double>((*b)->channels.size()))) : std::nullopt;
    });
    define_operation(interpreter, *proto, "getChannelData", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<AudioBufferObject*> const b = this_as<AudioBufferObject>(interp, this_value);
        if (!b)
            return std::nullopt;
        std::optional<double> const c = interp.to_number(js::argument(args, 0));
        if (!c)
            return std::nullopt;
        if (*c < 0 || *c >= static_cast<double>((*b)->channels.size()))
            return internals_of(interp).throw_dom_exception("IndexSizeError", "The channel index is out of range.");
        return (*b)->channels[static_cast<std::size_t>(*c)];
    });
    for (int to_channel = 0; to_channel < 2; ++to_channel) {
        define_operation(interpreter, *proto, to_channel ? "copyToChannel" : "copyFromChannel", 2,
            [to_channel](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                Realm::Internals& internals = internals_of(interp);
                std::optional<AudioBufferObject*> const b = this_as<AudioBufferObject>(interp, this_value);
                if (!b)
                    return std::nullopt;
                auto* array = float_array(js::argument(args, 0));
                if (!array)
                    return interp.throw_type_error("The first argument is not a Float32Array.");
                std::optional<double> const c = interp.to_number(js::argument(args, 1));
                std::optional<double> const start = args.size() > 2 ? interp.to_number(args[2]) : std::optional<double>(0);
                if (!c || !start)
                    return std::nullopt;
                if (*c < 0 || *c >= static_cast<double>((*b)->channels.size()))
                    return internals.throw_dom_exception("IndexSizeError", "The channel index is out of range.");
                auto* channel = float_array((*b)->channels[static_cast<std::size_t>(*c)]);
                float* own = channel ? float_data(*channel) : nullptr;
                float* other = float_data(*array);
                if (!own || !other || *start < 0)
                    return js::Value::undefined();
                std::size_t const offset = static_cast<std::size_t>(*start);
                if (offset >= (*b)->length)
                    return js::Value::undefined();
                std::size_t const count = std::min(array->length(), (*b)->length - offset);
                if (to_channel)
                    std::memmove(own + offset, other, count * sizeof(float));
                else
                    std::memmove(other, own + offset, count * sizeof(float));
                return js::Value::undefined();
            });
    }

    (void)define_interface(in, "PeriodicWave", in.prototype("Object"),
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            if (!context_argument(internals, js::argument(args, 0)))
                return std::nullopt;
            js::Value const options = js::argument(args, 1);
            js::Value real = js::Value::undefined(), imag = js::Value::undefined();
            bool normalize = true;
            if (options.is_object()) {
                std::optional<js::Value> const r = interp.get(options, "real");
                std::optional<js::Value> const i = r ? interp.get(options, "imag") : std::nullopt;
                std::optional<js::Value> const d = i ? interp.get(options, "disableNormalization") : std::nullopt;
                if (!d)
                    return std::nullopt;
                real = *r;
                imag = *i;
                normalize = !js::Interpreter::to_boolean(*d);
            }
            return make_periodic_wave(internals, real, imag, normalize);
        },
        1);
}

// --- The contexts ------------------------------------------------------------------------

AudioContextObject* make_context(Realm::Internals& in, js::Object* prototype, float rate, int channels, bool offline, std::size_t length)
{
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    auto* context = interp.heap().allocate<AudioContextObject>(prototype);
    interp.root(js::Value::object(context));
    context->offline = offline;
    context->length = length;
    context->core = std::make_shared<ContextCore>();
    context->core->graph = std::make_unique<wa::Graph>(rate);
    context->core->channels = channels;
    context->core->remote = in.agent.remote_tasks;
    context->core->alive = in.alive;
    AudioNodeObject* destination = make_node(in, *context, NodeKind::Destination, "AudioDestinationNode");
    context->destination = js::Value::object(destination);
    {
        std::lock_guard const lock(context->core->graph->mutex());
        context->core->graph->set_destination(destination->node);
    }
    auto* listener = interp.heap().allocate<PlainPlatformObject>(in.prototype("AudioListener"), in.realm_record);
    context->listener = js::Value::object(listener);
    return context;
}

void start_realtime(Realm::Internals& in, AudioContextObject& context)
{
    ContextCore& core = *context.core;
    if (!core.device && !core.thread.joinable()) {
        platform::AudioFormat format;
        format.rate = static_cast<unsigned>(core.graph->sample_rate());
        format.channels = static_cast<unsigned>(core.channels);
        std::string error;
        if (in.hooks.open_audio)
            core.device = in.hooks.open_audio(format, error);
        else
            core.device = platform::AudioDevice::open(format, "Sashfold", error);
    }
    {
        std::lock_guard const lock(core.mutex);
        core.running = true;
    }
    core.start_thread();
    core.wake.notify_all();
}

void install_contexts(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    (void)define_interface(in, "AudioListener", in.prototype("Object"));
    js::Object* base = define_interface(in, "BaseAudioContext", in.prototype("EventTarget"));
    define_getter(in, *base, "destination", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
        return c ? std::optional((*c)->destination) : std::nullopt;
    });
    define_getter(in, *base, "listener", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
        return c ? std::optional((*c)->listener) : std::nullopt;
    });
    define_getter(in, *base, "sampleRate", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
        return c ? std::optional(js::Value::number((*c)->core->graph->sample_rate())) : std::nullopt;
    });
    define_getter(in, *base, "currentTime", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
        return c ? std::optional(js::Value::number((*c)->core->graph->current_time())) : std::nullopt;
    });
    define_getter(in, *base, "state", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
        return c ? std::optional(internals_of(interp).string((*c)->state)) : std::nullopt;
    });
    static constexpr std::string_view handlers[] = { "statechange" };
    define_event_handlers(in, *base, handlers);
    struct Factory {
        char const* method;
        NodeKind kind;
        char const* interface;
    };
    static constexpr Factory factories[] = {
        { "createGain", NodeKind::Gain, "GainNode" },
        { "createBufferSource", NodeKind::BufferSource, "AudioBufferSourceNode" },
        { "createOscillator", NodeKind::Oscillator, "OscillatorNode" },
        { "createConstantSource", NodeKind::ConstantSource, "ConstantSourceNode" },
        { "createAnalyser", NodeKind::Analyser, "AnalyserNode" },
    };
    for (Factory const& f : factories) {
        NodeKind const kind = f.kind;
        std::string const interface = f.interface;
        define_operation(interpreter, *base, f.method, 0, [kind, interface](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
            if (!c)
                return std::nullopt;
            return js::Value::object(make_node(internals_of(interp), **c, kind, interface));
        });
    }
    define_operation(interpreter, *base, "createBuffer", 3, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        if (!this_as<AudioContextObject>(interp, this_value))
            return std::nullopt;
        std::optional<double> const channels = interp.to_number(js::argument(args, 0));
        std::optional<double> const length = channels ? interp.to_number(js::argument(args, 1)) : std::nullopt;
        std::optional<double> const rate = length ? interp.to_number(js::argument(args, 2)) : std::nullopt;
        if (!rate)
            return std::nullopt;
        std::optional<AudioBufferObject*> const made = make_buffer(internals_of(interp), static_cast<std::size_t>(std::max(0.0, *channels)),
            static_cast<std::size_t>(std::max(0.0, *length)), static_cast<float>(*rate));
        if (!made)
            return std::nullopt;
        return js::Value::object(*made);
    });
    define_operation(interpreter, *base, "createPeriodicWave", 2, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        if (!this_as<AudioContextObject>(interp, this_value))
            return std::nullopt;
        if (!js::argument(args, 0).is_object() || !js::argument(args, 1).is_object())
            return interp.throw_type_error("createPeriodicWave needs real and imag.");
        bool normalize = true;
        if (args.size() > 2 && args[2].is_object()) {
            std::optional<js::Value> const d = interp.get(args[2], "disableNormalization");
            if (!d)
                return std::nullopt;
            normalize = !js::Interpreter::to_boolean(*d);
        }
        return make_periodic_wave(internals, args[0], args[1], normalize);
    });
    // decodeAudioData(data, success, error) (§1.1.6): the bytes detached
    // from the script, decoded on a thread of its own, the result resampled
    // to the context's rate and handed back in a task — a promise, and the
    // callbacks if given.
    define_promise_operation(interpreter, *base, "decodeAudioData", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
        if (!c)
            return std::nullopt;
        auto* array = value_as<js::ArrayBufferObject>(js::argument(args, 0));
        if (!array)
            return interp.throw_type_error("The data is not an ArrayBuffer.");
        std::optional<js::PromiseCapability> const capability = js::new_promise_capability(interp, js::Value::object(interp.intrinsics().promise_constructor));
        if (!capability)
            return std::nullopt;
        auto bytes = std::make_shared<std::vector<std::uint8_t>>(array->data(), array->data() + array->byte_length());
        array->detach();
        struct Pending {
            js::Persistent resolve, reject, success, failure, context;
        };
        auto pending = std::make_shared<Pending>(Pending { js::Persistent(interp.heap(), capability->resolve), js::Persistent(interp.heap(), capability->reject),
            js::Persistent(interp.heap(), js::argument(args, 1)), js::Persistent(interp.heap(), js::argument(args, 2)), js::Persistent(interp.heap(), this_value) });
        float const rate = static_cast<float>((*c)->core->graph->sample_rate());
        std::shared_ptr<Agent::RemoteTasks> const remote = internals.agent.remote_tasks;
        std::weak_ptr<bool> const alive = internals.alive;
        Realm::Internals* in_ptr = &internals;
        std::thread([bytes, pending, rate, remote, alive, in_ptr] {
            std::string error;
            std::optional<media::DecodedAudio> decoded = media::decode_audio_file(*bytes, error);
            // Brought to the context's rate, channel by channel.
            if (decoded && static_cast<float>(decoded->sample_rate) != rate) {
                for (auto& channel : decoded->channels) {
                    media::Resampler resampler(1, decoded->sample_rate, static_cast<int>(rate));
                    std::vector<float> out;
                    resampler.resample(channel, out);
                    // The filter's delay flushed so the end is not cut.
                    std::vector<float> tail(64, 0.0f);
                    resampler.resample(tail, out);
                    std::size_t const want = static_cast<std::size_t>(std::llround(static_cast<double>(channel.size()) * static_cast<double>(rate) / decoded->sample_rate));
                    out.resize(want, 0.0f);
                    channel = std::move(out);
                }
                decoded->sample_rate = static_cast<int>(rate);
            }
            auto result = std::make_shared<std::optional<media::DecodedAudio>>(std::move(decoded));
            std::function<void()> task = [pending, result, alive, in_ptr, error] {
                if (alive.expired())
                    return;
                Realm::Internals& realm = *in_ptr;
                Realm::Internals::Entry const entry(realm);
                js::Interpreter& i = realm.interpreter;
                js::Interpreter::Roots const roots(i);
                if (!*result) {
                    js::Value const reason = dom_exception_value(realm, "EncodingError", "Unable to decode audio data: " + error);
                    i.root(reason);
                    js::Value const arguments[] = { reason };
                    if (pending->failure.value().is_object())
                        realm.call_reporting(pending->failure.value(), js::Value::undefined(), arguments, "decodeAudioData");
                    realm.call_reporting(pending->reject.value(), js::Value::undefined(), arguments, "decodeAudioData");
                    return;
                }
                media::DecodedAudio const& audio = **result;
                std::optional<AudioBufferObject*> const made = make_buffer(realm, audio.channels.size(), audio.channels.front().size(), static_cast<float>(audio.sample_rate));
                if (!made) {
                    i.clear_exception();
                    return;
                }
                i.root(js::Value::object(*made));
                for (std::size_t ch = 0; ch < audio.channels.size(); ++ch)
                    if (auto* fa = float_array((*made)->channels[ch]))
                        if (float* p = float_data(*fa))
                            std::memcpy(p, audio.channels[ch].data(), audio.channels[ch].size() * sizeof(float));
                js::Value const arguments[] = { js::Value::object(*made) };
                if (pending->success.value().is_object())
                    realm.call_reporting(pending->success.value(), js::Value::undefined(), arguments, "decodeAudioData");
                realm.call_reporting(pending->resolve.value(), js::Value::undefined(), arguments, "decodeAudioData");
            };
            std::function<void()> waker;
            {
                std::lock_guard const lock(remote->mutex);
                remote->tasks.push_back(std::move(task));
                waker = remote->wake;
            }
            if (waker)
                waker();
        }).detach();
        return capability->promise;
    });

    // AudioContext (§1.2).
    js::Object* realtime = define_interface(in, "AudioContext", base,
        [](js::Interpreter& interp, Args args, js::Object* new_target) -> Native {
            Realm::Internals& internals = internals_of(interp);
            float rate = 48000;
            js::Value const options = js::argument(args, 0);
            if (std::optional<double> const r = number_member(internals, options, "sampleRate")) {
                if (!(*r >= 3000 && *r <= 768000))
                    return internals.throw_dom_exception("NotSupportedError", "The sample rate must be between 3000 and 768000.");
                rate = static_cast<float>(*r);
            }
            if (interp.has_exception())
                return std::nullopt;
            js::Object* prototype = new_target ? internals.prototype("AudioContext") : internals.prototype("AudioContext");
            AudioContextObject* context = make_context(internals, prototype, rate, 2, false, 0);
            // Allowed to start (Chrome's and Firefox's autoplay rule): made
            // after the reader acted on the page, it runs; else it waits
            // for resume() after a click.
            bool const allowed = !internals.hooks.user_activation || internals.hooks.user_activation();
            if (allowed) {
                start_realtime(internals, *context);
                set_state(internals, *context, "running");
            }
            return js::Value::object(context);
        },
        0);
    define_getter(in, *realtime, "baseLatency", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
        return c ? std::optional(js::Value::number(wa::quantum / (*c)->core->graph->sample_rate())) : std::nullopt;
    });
    define_getter(in, *realtime, "outputLatency", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
        return c ? std::optional(js::Value::number(2880 / (*c)->core->graph->sample_rate())) : std::nullopt;
    });
    for (int which = 0; which < 3; ++which) {
        static constexpr char const* names[] = { "resume", "suspend", "close" };
        define_promise_operation(interpreter, *realtime, names[which], 0, [which](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
            if (!c)
                return std::nullopt;
            AudioContextObject& context = **c;
            if (context.state == "closed")
                return rejected_promise(interp, dom_exception_value(internals, "InvalidStateError", "The context is closed."));
            if (which == 0) {
                start_realtime(internals, context);
                set_state(internals, context, "running");
            } else {
                {
                    std::lock_guard const lock(context.core->mutex);
                    context.core->running = false;
                }
                if (which == 2 && context.core->device)
                    context.core->device->flush();
                set_state(internals, context, which == 1 ? "suspended" : "closed");
            }
            return resolved_promise(interp, js::Value::undefined());
        });
    }

    // OfflineAudioContext (§1.3): its whole length rendered in a task.
    js::Object* offline = define_interface(in, "OfflineAudioContext", base,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            double channels = 1, length = 0, rate = 0;
            js::Value const first = js::argument(args, 0);
            if (first.is_object() && args.size() == 1) {
                std::optional<double> const c = number_member(internals, first, "numberOfChannels");
                std::optional<double> const l = number_member(internals, first, "length");
                std::optional<double> const r = number_member(internals, first, "sampleRate");
                if (interp.has_exception())
                    return std::nullopt;
                if (!l || !r)
                    return interp.throw_type_error("length and sampleRate are required.");
                channels = c.value_or(1);
                length = *l;
                rate = *r;
            } else {
                if (args.size() < 3)
                    return interp.throw_type_error("OfflineAudioContext needs numberOfChannels, length and sampleRate.");
                std::optional<double> const c = interp.to_number(args[0]);
                std::optional<double> const l = c ? interp.to_number(args[1]) : std::nullopt;
                std::optional<double> const r = l ? interp.to_number(args[2]) : std::nullopt;
                if (!r)
                    return std::nullopt;
                channels = *c;
                length = *l;
                rate = *r;
            }
            if (channels < 1 || channels > 32)
                return internals.throw_dom_exception("NotSupportedError", "The number of channels must be between 1 and 32.");
            if (length < 1)
                return internals.throw_dom_exception("NotSupportedError", "The length must be at least 1.");
            if (!(rate >= 3000 && rate <= 768000))
                return internals.throw_dom_exception("NotSupportedError", "The sample rate must be between 3000 and 768000.");
            AudioContextObject* context = make_context(internals, internals.prototype("OfflineAudioContext"), static_cast<float>(rate),
                static_cast<int>(channels), true, static_cast<std::size_t>(length));
            return js::Value::object(context);
        },
        1);
    define_getter(in, *offline, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
        return c ? std::optional(js::Value::number(static_cast<double>((*c)->length))) : std::nullopt;
    });
    static constexpr std::string_view complete_handlers[] = { "complete" };
    define_event_handlers(in, *offline, complete_handlers);
    define_promise_operation(interpreter, *offline, "startRendering", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
        if (!c)
            return std::nullopt;
        AudioContextObject& context = **c;
        if (context.rendering_started)
            return rejected_promise(interp, dom_exception_value(internals, "InvalidStateError", "The rendering has already started."));
        context.rendering_started = true;
        std::optional<js::PromiseCapability> const capability = js::new_promise_capability(interp, js::Value::object(interp.intrinsics().promise_constructor));
        if (!capability)
            return std::nullopt;
        context.rendering.emplace_back(capability->resolve, capability->reject);
        set_state(internals, context, "running");
        auto keep = std::make_shared<js::Persistent>(interp.heap(), this_value);
        internals.post_task([&internals, keep] {
            Realm::Internals::Entry const entry(internals);
            js::Interpreter& i = internals.interpreter;
            auto* ctx = value_as<AudioContextObject>(keep->value());
            if (!ctx)
                return;
            ContextCore& core = *ctx->core;
            std::size_t const frames = ctx->length;
            int const channels = core.channels;
            std::vector<float> interleaved;
            interleaved.reserve((frames + wa::quantum) * static_cast<std::size_t>(channels));
            std::vector<std::function<void()>> notices;
            {
                std::lock_guard const lock(core.graph->mutex());
                while (interleaved.size() < frames * static_cast<std::size_t>(channels)) {
                    core.graph->render_quantum(interleaved, channels);
                    for (auto& n : core.graph->take_notices())
                        notices.push_back(std::move(n));
                }
            }
            for (auto& n : notices)
                internals.post_task(std::move(n));
            js::Interpreter::Roots const roots(i);
            std::optional<AudioBufferObject*> const made = make_buffer(internals, static_cast<std::size_t>(channels), frames, static_cast<float>(core.graph->sample_rate()));
            if (!made) {
                i.clear_exception();
                return;
            }
            i.root(js::Value::object(*made));
            for (int ch = 0; ch < channels; ++ch)
                if (auto* fa = float_array((*made)->channels[static_cast<std::size_t>(ch)]))
                    if (float* p = float_data(*fa))
                        for (std::size_t f = 0; f < frames; ++f)
                            p[f] = interleaved[f * static_cast<std::size_t>(channels) + static_cast<std::size_t>(ch)];
            set_state(internals, *ctx, "closed");
            auto taken = std::exchange(ctx->rendering, {});
            js::Value const arguments[] = { js::Value::object(*made) };
            for (auto const& [resolve, reject] : taken)
                internals.call_reporting(resolve, js::Value::undefined(), arguments, "startRendering");
            // The complete event, its renderedBuffer the same buffer.
            EventObject* event = internals.new_event("Event", "complete", false, false);
            i.root(js::Value::object(event));
            event->is_trusted = true;
            event->put(i.key("renderedBuffer"), js::Value::object(*made), js::Enumerable);
            internals.dispatch(*event, ctx);
        });
        return capability->promise;
    });
}

} // namespace

void install_webaudio(Realm::Internals& in)
{
    install_audio_param(in);
    install_audio_node(in);
    install_audio_nodes(in);
    install_buffers(in);
    install_contexts(in);
}

}
