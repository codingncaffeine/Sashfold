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
#include "bindings/MediaStream.h"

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
#include <unordered_map>

namespace sashfold::bindings {

namespace {

namespace wa = media::webaudio;

// --- The render side, shared with the render thread --------------------------------------

struct ContextCore {
    std::unique_ptr<wa::Graph> graph;
    std::unique_ptr<wa::Listener> listener;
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

    static constexpr std::size_t ahead = 2880;
    std::size_t device_room = 0; // the frames the device takes when it holds none
    // The render thread: keeps the device about 60 ms ahead (or the wall
    // clock, with no device), and hands the page what the render noticed.
    void run()
    {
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
                // How much is owed: what the device holds of it still is the
                // room it has less than when it was empty. It is asked once a
                // turn, for it may be another process that answers.
                double owed = 0;
                if (device) {
                    std::size_t const room = device->writable_frames();
                    std::size_t const held = device_room - std::min(device_room, room);
                    owed = held < ahead ? static_cast<double>(std::min(ahead - held, room)) : 0;
                } else {
                    double const wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
                    owed = wall * graph->sample_rate() + static_cast<double>(ahead) - static_cast<double>(graph->frame() - frame_at_start);
                }
                block.clear();
                {
                    std::lock_guard const lock(graph->mutex());
                    for (int q = 0; q < 64 && owed >= wa::quantum; ++q, owed -= wa::quantum)
                        graph->render_quantum(block, channels);
                }
                if (device && !block.empty())
                    device->write(block);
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
    Analyser,
    Splitter,
    Merger,
    Delay,
    StereoPanner,
    Panner,
    Biquad,
    IIRFilter,
    WaveShaper,
    Compressor,
    Convolver,
    ScriptProcessor,
    StreamSource,
    StreamDestination };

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
    bool normalize = true; // a convolver's
    js::Value stream = js::Value::null(); // the MediaStream a source hears or a destination fills
    void trace(js::Tracer& tracer) override
    {
        EventTargetObject::trace(tracer);
        tracer.visit(static_cast<js::Object*>(context));
        for (js::Value const& p : params)
            tracer.visit(p);
        tracer.visit(buffer);
        tracer.visit(stream);
    }
};

class AudioParamObject final : public js::Object {
public:
    explicit AudioParamObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    js::Object* owner = nullptr; // the node or listener the param is of
    AudioContextObject* context = nullptr;
    wa::Param* param = nullptr;
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(owner);
        tracer.visit(static_cast<js::Object*>(context));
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

class AudioListenerObject final : public js::Object {
public:
    explicit AudioListenerObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    AudioContextObject* context = nullptr;
    std::vector<js::Value> params; // position, forward, up: x, y, z each
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(static_cast<js::Object*>(context));
        for (js::Value const& p : params)
            tracer.visit(p);
    }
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
    made->context = owner.context;
    made->param = &param;
    return js::Value::object(made);
}

std::recursive_mutex& graph_mutex(AudioParamObject const& p) { return p.context->core->graph->mutex(); }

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
            return js::Value::number(static_cast<double>((*p)->param->value()));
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
        return p ? std::optional(js::Value::number(static_cast<double>((*p)->param->default_value()))) : std::nullopt;
    });
    define_getter(in, *proto, "minValue", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioParamObject*> const p = this_as<AudioParamObject>(interp, this_value);
        return p ? std::optional(js::Value::number(static_cast<double>((*p)->param->min_value()))) : std::nullopt;
    });
    define_getter(in, *proto, "maxValue", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioParamObject*> const p = this_as<AudioParamObject>(interp, this_value);
        return p ? std::optional(js::Value::number(static_cast<double>((*p)->param->max_value()))) : std::nullopt;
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
        made->params.push_back(make_param(in, *made, node->gain));
        made->node = node;
        break;
    }
    case NodeKind::BufferSource: {
        auto node = std::make_shared<wa::BufferSourceNode>(graph);
        made->params.push_back(make_param(in, *made, node->playback_rate));
        made->params.push_back(make_param(in, *made, node->detune));
        made->node = node;
        break;
    }
    case NodeKind::Oscillator: {
        auto node = std::make_shared<wa::OscillatorNode>(graph);
        made->params.push_back(make_param(in, *made, node->frequency));
        made->params.push_back(make_param(in, *made, node->detune));
        made->node = node;
        break;
    }
    case NodeKind::ConstantSource: {
        auto node = std::make_shared<wa::ConstantSourceNode>(graph);
        made->params.push_back(make_param(in, *made, node->offset));
        made->node = node;
        break;
    }
    case NodeKind::Analyser: {
        auto node = std::make_shared<wa::AnalyserNode>(graph);
        made->node = node;
        graph.add_pulled_alone(node);
        break;
    }
    default:
        // The rest are made by build_node and wrap_node.
        made->node = std::make_shared<wa::GainNode>(graph);
        break;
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
            if (param->context != from.context)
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
        return b ? std::optional(js::Value::number(static_cast<double>((*b)->sample_rate))) : std::nullopt;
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
                // A Float32Array argument without [AllowShared]: not over shared memory.
                if (array->buffer()->is_shared())
                    return interp.throw_type_error("The provided Float32Array value must not be shared.");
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

// --- The rest of the nodes (part B) ---------------------------------------------------------

// A native node wrapped: its params made in the order the node lists them,
// which is the order the interface's getters read them in.
AudioNodeObject* wrap_node(Realm::Internals& in, AudioContextObject& context, std::shared_ptr<wa::Node> node, NodeKind kind, std::string_view interface)
{
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    auto* made = interp.heap().allocate<AudioNodeObject>(in.prototype(interface), kind);
    interp.root(js::Value::object(made));
    made->context = &context;
    made->node = node;
    for (wa::Param* p : node->params())
        made->params.push_back(make_param(in, *made, *p));
    wa::Graph& graph = *context.core->graph;
    std::lock_guard const lock(graph.mutex());
    graph.add_node(node);
    if (node->pulled_alone())
        graph.add_pulled_alone(node);
    return made;
}

std::optional<std::vector<double>> number_sequence(Realm::Internals& in, js::Value const& v)
{
    js::Interpreter& interp = in.interpreter;
    std::optional<js::Value> const length = v.is_object() ? interp.get(v, "length") : std::nullopt;
    std::optional<double> const n = length ? interp.to_number(*length) : std::nullopt;
    if (!n) {
        if (!interp.has_exception())
            interp.throw_type_error("The value is not a sequence.");
        return std::nullopt;
    }
    std::vector<double> out;
    for (std::size_t i = 0; i < static_cast<std::size_t>(std::max(0.0, *n)); ++i) {
        std::optional<js::Value> const item = interp.get(v, std::to_string(i));
        std::optional<double> const x = item ? finite_number(in, *item, "element") : std::nullopt;
        if (!x)
            return std::nullopt;
        out.push_back(*x);
    }
    return out;
}

// Sets a string member from the options, checked against its values.
bool string_option(Realm::Internals& in, js::Value const& options, std::string_view name, std::initializer_list<std::string_view> allowed, std::string& into)
{
    if (!options.is_object())
        return true;
    std::optional<js::Value> const v = in.interpreter.get(options, name);
    if (!v)
        return false;
    if (v->is_undefined())
        return true;
    std::optional<std::string> const text = in.to_utf8(*v);
    if (!text)
        return false;
    if (std::find(allowed.begin(), allowed.end(), *text) == allowed.end()) {
        in.interpreter.throw_type_error("The value is not one of the enumeration's values.");
        return false;
    }
    into = *text;
    return true;
}

void set_convolver_buffer(Realm::Internals& in, AudioNodeObject& node, js::Value const& buffer);
void wire_script_processor(Realm::Internals& in, AudioNodeObject& node);

// Makes a part-B node from its options dictionary (what each constructor
// and factory passes), with the errors §1.11 to §1.33 name.
Native build_node(Realm::Internals& in, AudioContextObject& context, NodeKind kind, js::Value const& options)
{
    js::Interpreter& interp = in.interpreter;
    wa::Graph& graph = *context.core->graph;
    std::shared_ptr<wa::Node> native;
    char const* interface = "";
    switch (kind) {
    case NodeKind::Splitter:
    case NodeKind::Merger: {
        std::optional<double> const n = number_member(in, options, kind == NodeKind::Splitter ? "numberOfOutputs" : "numberOfInputs");
        if (interp.has_exception())
            return std::nullopt;
        double const count = n.value_or(6);
        if (count < 1 || count > 32)
            return in.throw_dom_exception("IndexSizeError", "The number of channels must be between 1 and 32.");
        if (kind == NodeKind::Splitter)
            native = std::make_shared<wa::ChannelSplitterNode>(graph, static_cast<int>(count));
        else
            native = std::make_shared<wa::ChannelMergerNode>(graph, static_cast<int>(count));
        interface = kind == NodeKind::Splitter ? "ChannelSplitterNode" : "ChannelMergerNode";
        break;
    }
    case NodeKind::Delay: {
        std::optional<double> const max = number_member(in, options, "maxDelayTime");
        if (interp.has_exception())
            return std::nullopt;
        double const m = max.value_or(1);
        if (!(m > 0 && m < 180))
            return in.throw_dom_exception("NotSupportedError", "The maximum delay must be above 0 and below 180 seconds.");
        native = std::make_shared<wa::DelayNode>(graph, m);
        interface = "DelayNode";
        break;
    }
    case NodeKind::StereoPanner:
        native = std::make_shared<wa::StereoPannerNode>(graph);
        interface = "StereoPannerNode";
        break;
    case NodeKind::Panner:
        native = std::make_shared<wa::PannerNode>(graph, *context.core->listener);
        interface = "PannerNode";
        break;
    case NodeKind::Biquad:
        native = std::make_shared<wa::BiquadFilterNode>(graph);
        interface = "BiquadFilterNode";
        break;
    case NodeKind::IIRFilter: {
        std::optional<js::Value> const ff = options.is_object() ? interp.get(options, "feedforward") : std::nullopt;
        std::optional<js::Value> const fb = ff ? interp.get(options, "feedback") : std::nullopt;
        if (!fb || ff->is_undefined() || fb->is_undefined())
            return interp.has_exception() ? Native(std::nullopt) : interp.throw_type_error("feedforward and feedback are required.");
        std::optional<std::vector<double>> const b = number_sequence(in, *ff);
        std::optional<std::vector<double>> const a = b ? number_sequence(in, *fb) : std::nullopt;
        if (!a)
            return std::nullopt;
        if (b->empty() || b->size() > 20 || a->empty() || a->size() > 20)
            return in.throw_dom_exception("NotSupportedError", "The coefficients must number 1 to 20.");
        if (std::all_of(b->begin(), b->end(), [](double v) { return v == 0; }))
            return in.throw_dom_exception("InvalidStateError", "The feedforward coefficients are all zero.");
        if ((*a)[0] == 0)
            return in.throw_dom_exception("InvalidStateError", "The first feedback coefficient is zero.");
        native = std::make_shared<wa::IIRFilterNode>(graph, *b, *a);
        interface = "IIRFilterNode";
        break;
    }
    case NodeKind::WaveShaper:
        native = std::make_shared<wa::WaveShaperNode>(graph);
        interface = "WaveShaperNode";
        break;
    case NodeKind::Compressor:
        native = std::make_shared<wa::DynamicsCompressorNode>(graph);
        interface = "DynamicsCompressorNode";
        break;
    case NodeKind::Convolver:
        native = std::make_shared<wa::ConvolverNode>(graph);
        interface = "ConvolverNode";
        break;
    default:
        return interp.throw_type_error("Not a node this builder makes.");
    }
    AudioNodeObject* node = wrap_node(in, context, native, kind, interface);
    js::Interpreter::Roots const roots(interp);
    interp.root(js::Value::object(node));
    if (!apply_node_options(in, *node, options))
        return std::nullopt;
    // Each param's initial value from the options, by the names the node
    // gives them in its interface.
    static constexpr std::pair<NodeKind, std::array<char const*, 6>> param_names[] = {
        { NodeKind::Delay, { "delayTime" } },
        { NodeKind::StereoPanner, { "pan" } },
        { NodeKind::Panner, { "positionX", "positionY", "positionZ", "orientationX", "orientationY", "orientationZ" } },
        { NodeKind::Biquad, { "frequency", "detune", "Q", "gain" } },
        { NodeKind::Compressor, { "threshold", "knee", "ratio", "attack", "release" } },
    };
    for (auto const& [k, names] : param_names) {
        if (k != kind)
            continue;
        for (std::size_t i = 0; i < names.size() && names[i]; ++i)
            if (!apply_param_option(in, *node, options, names[i], i))
                return std::nullopt;
    }
    std::lock_guard const lock(graph.mutex());
    if (kind == NodeKind::Panner) {
        auto* p = static_cast<wa::PannerNode*>(native.get());
        if (!string_option(in, options, "panningModel", { "equalpower", "HRTF" }, p->panning_model)
            || !string_option(in, options, "distanceModel", { "linear", "inverse", "exponential" }, p->distance_model))
            return std::nullopt;
        struct Field {
            char const* name;
            double wa::PannerNode::* member;
        };
        static constexpr Field fields[] = { { "refDistance", &wa::PannerNode::ref_distance }, { "maxDistance", &wa::PannerNode::max_distance },
            { "rolloffFactor", &wa::PannerNode::rolloff_factor }, { "coneInnerAngle", &wa::PannerNode::cone_inner_angle },
            { "coneOuterAngle", &wa::PannerNode::cone_outer_angle }, { "coneOuterGain", &wa::PannerNode::cone_outer_gain } };
        for (Field const& f : fields) {
            std::optional<double> const v = number_member(in, options, f.name);
            if (interp.has_exception())
                return std::nullopt;
            if (v)
                p->*f.member = *v;
        }
        if (p->ref_distance < 0 || p->max_distance <= 0 || p->rolloff_factor < 0)
            return interp.throw_range_error("A distance or the rolloff is out of range.");
        if (p->cone_outer_gain < 0 || p->cone_outer_gain > 1)
            return in.throw_dom_exception("InvalidStateError", "coneOuterGain must be between 0 and 1.");
    } else if (kind == NodeKind::Biquad) {
        auto* b = static_cast<wa::BiquadFilterNode*>(native.get());
        if (!string_option(in, options, "type", { "lowpass", "highpass", "bandpass", "lowshelf", "highshelf", "peaking", "notch", "allpass" }, b->type))
            return std::nullopt;
    } else if (kind == NodeKind::WaveShaper && options.is_object()) {
        auto* w = static_cast<wa::WaveShaperNode*>(native.get());
        std::optional<js::Value> const curve = interp.get(options, "curve");
        if (!curve)
            return std::nullopt;
        if (!curve->is_undefined() && !curve->is_null()) {
            std::optional<std::vector<double>> const values = number_sequence(in, *curve);
            if (!values)
                return std::nullopt;
            if (values->size() < 2)
                return in.throw_dom_exception("InvalidStateError", "A curve needs at least two values.");
            w->curve.assign(values->begin(), values->end());
        }
        std::string over = "none";
        if (!string_option(in, options, "oversample", { "none", "2x", "4x" }, over))
            return std::nullopt;
        w->oversample = over == "4x" ? 4 : over == "2x" ? 2 : 1;
    } else if (kind == NodeKind::Convolver && options.is_object()) {
        std::optional<js::Value> const normalize = interp.get(options, "disableNormalization");
        std::optional<js::Value> const buffer = normalize ? interp.get(options, "buffer") : std::nullopt;
        if (!buffer)
            return std::nullopt;
        node->normalize = !js::Interpreter::to_boolean(*normalize);
        if (!buffer->is_undefined() && !buffer->is_null())
            set_convolver_buffer(in, *node, *buffer);
        if (interp.has_exception())
            return std::nullopt;
    }
    return js::Value::object(node);
}

void set_convolver_buffer(Realm::Internals& in, AudioNodeObject& node, js::Value const& buffer)
{
    auto* data = value_as<AudioBufferObject>(buffer);
    if (!data && !buffer.is_null()) {
        in.interpreter.throw_type_error("The buffer is not an AudioBuffer.");
        return;
    }
    if (data) {
        if (data->channels.size() != 1 && data->channels.size() != 2 && data->channels.size() != 4) {
            in.throw_dom_exception("NotSupportedError", "A convolver's buffer has 1, 2 or 4 channels.");
            return;
        }
        if (static_cast<double>(data->sample_rate) != node.context->core->graph->sample_rate()) {
            in.throw_dom_exception("NotSupportedError", "A convolver's buffer must be at the context's rate.");
            return;
        }
    }
    node.buffer = buffer;
    std::lock_guard const lock(node.context->core->graph->mutex());
    static_cast<wa::ConvolverNode*>(node.node.get())->set_buffer(data ? acquire(*data) : nullptr, node.normalize);
}

// Frequency responses (§1.13.4, §1.21.3): three Float32Arrays, the first's
// frequencies read and the other two written as far as all three reach.
Native frequency_response(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    Realm::Internals& in = internals_of(interp);
    std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
    if (!n)
        return std::nullopt;
    js::TypedArrayObject* arrays[3];
    for (std::size_t i = 0; i < 3; ++i) {
        arrays[i] = float_array(js::argument(args, i));
        if (!arrays[i])
            return interp.throw_type_error("The arguments must be Float32Arrays.");
    }
    if (arrays[1]->length() != arrays[0]->length() || arrays[2]->length() != arrays[0]->length())
        return in.throw_dom_exception("InvalidAccessError", "The three arrays must be the same length.");
    float* hz = float_data(*arrays[0]);
    if (!hz)
        return js::Value::undefined();
    std::vector<float> const frequencies(hz, hz + arrays[0]->length());
    std::vector<float> magnitude, phase;
    {
        std::lock_guard const lock((*n)->context->core->graph->mutex());
        if ((*n)->kind == NodeKind::Biquad)
            static_cast<wa::BiquadFilterNode*>((*n)->node.get())->frequency_response(frequencies, magnitude, phase);
        else
            static_cast<wa::IIRFilterNode*>((*n)->node.get())->frequency_response(frequencies, magnitude, phase);
    }
    if (float* m = float_data(*arrays[1]))
        std::copy(magnitude.begin(), magnitude.end(), m);
    if (float* p = float_data(*arrays[2]))
        std::copy(phase.begin(), phase.end(), p);
    return js::Value::undefined();
}

// The script processor's audioprocess (§1.30): an AudioProcessingEvent
// with the input and an output buffer to fill. An offline context's render
// runs on the page's thread, so the handler is called there and then; a
// realtime one hands the input over in a task and plays what the last
// handler wrote.
void wire_script_processor(Realm::Internals& in, AudioNodeObject& node)
{
    auto* processor = static_cast<wa::ScriptProcessorNode*>(node.node.get());
    struct Shared {
        std::mutex mutex;
        std::vector<std::vector<float>> ready;
    };
    auto shared = std::make_shared<Shared>();
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(&node));
    Realm::Internals* in_ptr = &in;
    std::weak_ptr<bool> const alive = in.alive;
    bool const offline = node.context->offline;
    float const rate = static_cast<float>(node.context->core->graph->sample_rate());
    auto run = [in_ptr, held, rate](std::vector<std::vector<float>> const& input, std::vector<std::vector<float>>& output, double time) {
        Realm::Internals& realm = *in_ptr;
        js::Interpreter& interp = realm.interpreter;
        js::Interpreter::Roots const roots(interp);
        auto* n = value_as<AudioNodeObject>(held->value());
        if (!n)
            return;
        std::size_t const frames = input.empty() ? 0 : input[0].size();
        std::optional<AudioBufferObject*> const in_buffer = make_buffer(realm, std::max<std::size_t>(input.size(), 1), frames, rate);
        if (in_buffer)
            interp.root(js::Value::object(*in_buffer)); // before the next is made
        std::optional<AudioBufferObject*> const out_buffer = in_buffer ? make_buffer(realm, std::max<std::size_t>(output.size(), 1), frames, rate) : std::nullopt;
        if (!out_buffer) {
            interp.clear_exception();
            return;
        }
        interp.root(js::Value::object(*out_buffer));
        for (std::size_t c = 0; c < input.size(); ++c)
            if (auto* a = float_array((*in_buffer)->channels[c]))
                if (float* p = float_data(*a))
                    std::copy(input[c].begin(), input[c].end(), p);
        EventObject* event = realm.new_event("AudioProcessingEvent", "audioprocess", false, false);
        interp.root(js::Value::object(event));
        event->is_trusted = true;
        event->put(interp.key("inputBuffer"), js::Value::object(*in_buffer), js::Enumerable);
        event->put(interp.key("outputBuffer"), js::Value::object(*out_buffer), js::Enumerable);
        event->put(interp.key("playbackTime"), js::Value::number(time), js::Enumerable);
        realm.dispatch(*event, n);
        for (std::size_t c = 0; c < output.size(); ++c)
            if (auto* a = float_array((*out_buffer)->channels[c]))
                if (float* p = float_data(*a))
                    std::copy(p, p + std::min(frames, output[c].size()), output[c].begin());
    };
    if (offline) {
        processor->handler = run;
        return;
    }
    std::shared_ptr<Agent::RemoteTasks> const remote = in.agent.remote_tasks;
    processor->handler = [shared, remote, alive, in_ptr, run](std::vector<std::vector<float>> const& input, std::vector<std::vector<float>>& output, double time) {
        {
            std::lock_guard const lock(shared->mutex);
            if (shared->ready.size() == output.size())
                output = shared->ready;
        }
        auto copy = std::make_shared<std::vector<std::vector<float>>>(input);
        std::size_t const channels = output.size();
        std::size_t const frames = output.empty() ? 0 : output[0].size();
        std::function<void()> task = [shared, copy, alive, in_ptr, run, channels, frames, time] {
            if (alive.expired())
                return;
            Realm::Internals::Entry const entry(*in_ptr);
            std::vector<std::vector<float>> made(channels, std::vector<float>(frames, 0.0f));
            run(*copy, made, time);
            std::lock_guard const lock(shared->mutex);
            shared->ready = std::move(made);
        };
        std::function<void()> waker;
        {
            std::lock_guard const lock(remote->mutex);
            remote->tasks.push_back(std::move(task));
            waker = remote->wake;
        }
        if (waker)
            waker();
    };
}

void install_more_nodes(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    struct Kind {
        char const* interface;
        NodeKind kind;
    };
    static constexpr Kind kinds[] = { { "ChannelSplitterNode", NodeKind::Splitter }, { "ChannelMergerNode", NodeKind::Merger },
        { "DelayNode", NodeKind::Delay }, { "StereoPannerNode", NodeKind::StereoPanner }, { "PannerNode", NodeKind::Panner },
        { "BiquadFilterNode", NodeKind::Biquad }, { "IIRFilterNode", NodeKind::IIRFilter }, { "WaveShaperNode", NodeKind::WaveShaper },
        { "DynamicsCompressorNode", NodeKind::Compressor }, { "ConvolverNode", NodeKind::Convolver } };
    std::unordered_map<std::string_view, js::Object*> protos;
    for (Kind const& k : kinds) {
        NodeKind const kind = k.kind;
        protos[k.interface] = define_interface(in, k.interface, in.prototype("AudioNode"),
            [kind](js::Interpreter& interp, Args args, js::Object*) -> Native {
                Realm::Internals& internals = internals_of(interp);
                std::optional<AudioContextObject*> const context = context_argument(internals, js::argument(args, 0));
                if (!context)
                    return std::nullopt;
                if (kind == NodeKind::IIRFilter && !js::argument(args, 1).is_object())
                    return interp.throw_type_error("IIRFilterNode needs its options.");
                return build_node(internals, **context, kind, js::argument(args, 1));
            },
            kind == NodeKind::IIRFilter ? 2 : 1);
    }
    define_param_getter(in, *protos["DelayNode"], "delayTime", 0);
    define_param_getter(in, *protos["StereoPannerNode"], "pan", 0);
    {
        js::Object& p = *protos["PannerNode"];
        static constexpr char const* params[] = { "positionX", "positionY", "positionZ", "orientationX", "orientationY", "orientationZ" };
        for (std::size_t i = 0; i < 6; ++i)
            define_param_getter(in, p, params[i], i);
        for (int which = 0; which < 2; ++which) {
            define_getter(
                in, p, which ? "distanceModel" : "panningModel",
                [which](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                    std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                    if (!n)
                        return std::nullopt;
                    auto* panner = static_cast<wa::PannerNode*>((*n)->node.get());
                    return internals_of(interp).string(which ? panner->distance_model : panner->panning_model);
                },
                [which](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                    std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                    if (!n)
                        return std::nullopt;
                    std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
                    if (!text)
                        return std::nullopt;
                    bool const valid = which ? (*text == "linear" || *text == "inverse" || *text == "exponential") : (*text == "equalpower" || *text == "HRTF");
                    if (!valid)
                        return js::Value::undefined();
                    auto* panner = static_cast<wa::PannerNode*>((*n)->node.get());
                    std::lock_guard const lock((*n)->context->core->graph->mutex());
                    (which ? panner->distance_model : panner->panning_model) = *text;
                    return js::Value::undefined();
                });
        }
        static constexpr char const* numbers[] = { "refDistance", "maxDistance", "rolloffFactor", "coneInnerAngle", "coneOuterAngle", "coneOuterGain" };
        for (int which = 0; which < 6; ++which) {
            define_getter(
                in, p, numbers[which],
                [which](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                    std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                    if (!n)
                        return std::nullopt;
                    auto* panner = static_cast<wa::PannerNode*>((*n)->node.get());
                    double const* values[] = { &panner->ref_distance, &panner->max_distance, &panner->rolloff_factor, &panner->cone_inner_angle,
                        &panner->cone_outer_angle, &panner->cone_outer_gain };
                    return js::Value::number(*values[which]);
                },
                [which](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                    Realm::Internals& internals = internals_of(interp);
                    std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                    if (!n)
                        return std::nullopt;
                    std::optional<double> const v = finite_number(internals, js::argument(args, 0), numbers[which]);
                    if (!v)
                        return std::nullopt;
                    if ((which == 0 || which == 2) && *v < 0)
                        return interp.throw_range_error("The value must not be negative.");
                    if (which == 1 && *v <= 0)
                        return interp.throw_range_error("maxDistance must be positive.");
                    if (which == 5 && (*v < 0 || *v > 1))
                        return internals.throw_dom_exception("InvalidStateError", "coneOuterGain must be between 0 and 1.");
                    auto* panner = static_cast<wa::PannerNode*>((*n)->node.get());
                    double* values[] = { &panner->ref_distance, &panner->max_distance, &panner->rolloff_factor, &panner->cone_inner_angle,
                        &panner->cone_outer_angle, &panner->cone_outer_gain };
                    std::lock_guard const lock((*n)->context->core->graph->mutex());
                    *values[which] = *v;
                    return js::Value::undefined();
                });
        }
        for (int orientation = 0; orientation < 2; ++orientation) {
            define_operation(interpreter, p, orientation ? "setOrientation" : "setPosition", 3,
                [orientation](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                    std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                    if (!n)
                        return std::nullopt;
                    double values[3];
                    for (std::size_t i = 0; i < 3; ++i) {
                        std::optional<double> const v = finite_number(internals_of(interp), js::argument(args, i), "coordinate");
                        if (!v)
                            return std::nullopt;
                        values[i] = *v;
                    }
                    std::lock_guard const lock((*n)->context->core->graph->mutex());
                    for (std::size_t i = 0; i < 3; ++i)
                        value_as<AudioParamObject>((*n)->params[(orientation ? 3 : 0) + i])->param->set_value(static_cast<float>(values[i]));
                    return js::Value::undefined();
                });
        }
    }
    {
        js::Object& p = *protos["BiquadFilterNode"];
        static constexpr char const* params[] = { "frequency", "detune", "Q", "gain" };
        for (std::size_t i = 0; i < 4; ++i)
            define_param_getter(in, p, params[i], i);
        define_getter(
            in, p, "type",
            [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                return n ? std::optional(internals_of(interp).string(static_cast<wa::BiquadFilterNode*>((*n)->node.get())->type)) : std::nullopt;
            },
            [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                if (!n)
                    return std::nullopt;
                std::optional<std::string> const t = internals_of(interp).to_utf8(js::argument(args, 0));
                if (!t)
                    return std::nullopt;
                static constexpr std::string_view types[] = { "lowpass", "highpass", "bandpass", "lowshelf", "highshelf", "peaking", "notch", "allpass" };
                if (std::find(std::begin(types), std::end(types), *t) == std::end(types))
                    return js::Value::undefined();
                std::lock_guard const lock((*n)->context->core->graph->mutex());
                static_cast<wa::BiquadFilterNode*>((*n)->node.get())->type = *t;
                return js::Value::undefined();
            });
        define_operation(interpreter, p, "getFrequencyResponse", 3, frequency_response);
    }
    define_operation(interpreter, *protos["IIRFilterNode"], "getFrequencyResponse", 3, frequency_response);
    {
        js::Object& p = *protos["WaveShaperNode"];
        define_getter(
            in, p, "curve",
            [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                if (!n)
                    return std::nullopt;
                auto* w = static_cast<wa::WaveShaperNode*>((*n)->node.get());
                if (w->curve.empty())
                    return js::Value::null();
                std::optional<js::TypedArrayObject*> const array = js::new_typed_array(interp, js::ElementType::Float32, static_cast<double>(w->curve.size()));
                if (!array)
                    return std::nullopt;
                if (float* d = float_data(**array))
                    std::copy(w->curve.begin(), w->curve.end(), d);
                return js::Value::object(*array);
            },
            [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                Realm::Internals& internals = internals_of(interp);
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                if (!n)
                    return std::nullopt;
                js::Value const given = js::argument(args, 0);
                std::vector<float> values;
                if (!given.is_null()) {
                    auto* array = float_array(given);
                    if (!array)
                        return interp.throw_type_error("The curve is not a Float32Array.");
                    if (float* d = float_data(*array))
                        values.assign(d, d + array->length());
                    if (values.size() < 2)
                        return internals.throw_dom_exception("InvalidStateError", "A curve needs at least two values.");
                }
                std::lock_guard const lock((*n)->context->core->graph->mutex());
                static_cast<wa::WaveShaperNode*>((*n)->node.get())->curve = std::move(values);
                return js::Value::undefined();
            });
        define_getter(
            in, p, "oversample",
            [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                if (!n)
                    return std::nullopt;
                int const o = static_cast<wa::WaveShaperNode*>((*n)->node.get())->oversample;
                return internals_of(interp).string(o == 4 ? "4x" : o == 2 ? "2x" : "none");
            },
            [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                if (!n)
                    return std::nullopt;
                std::optional<std::string> const t = internals_of(interp).to_utf8(js::argument(args, 0));
                if (!t)
                    return std::nullopt;
                if (*t != "none" && *t != "2x" && *t != "4x")
                    return js::Value::undefined();
                std::lock_guard const lock((*n)->context->core->graph->mutex());
                static_cast<wa::WaveShaperNode*>((*n)->node.get())->oversample = *t == "4x" ? 4 : *t == "2x" ? 2 : 1;
                return js::Value::undefined();
            });
    }
    {
        js::Object& p = *protos["DynamicsCompressorNode"];
        static constexpr char const* params[] = { "threshold", "knee", "ratio", "attack", "release" };
        for (std::size_t i = 0; i < 5; ++i)
            define_param_getter(in, p, params[i], i);
        define_getter(in, p, "reduction", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            if (!n)
                return std::nullopt;
            std::lock_guard const lock((*n)->context->core->graph->mutex());
            return js::Value::number(static_cast<double>(static_cast<wa::DynamicsCompressorNode*>((*n)->node.get())->reduction));
        });
    }
    {
        js::Object& p = *protos["ConvolverNode"];
        define_getter(
            in, p, "buffer",
            [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                return n ? std::optional((*n)->buffer) : std::nullopt;
            },
            [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                if (!n)
                    return std::nullopt;
                set_convolver_buffer(internals_of(interp), **n, js::argument(args, 0));
                if (interp.has_exception())
                    return std::nullopt;
                return js::Value::undefined();
            });
        define_getter(
            in, p, "normalize",
            [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                return n ? std::optional(js::Value::boolean((*n)->normalize)) : std::nullopt;
            },
            [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
                if (!n)
                    return std::nullopt;
                (*n)->normalize = js::Interpreter::to_boolean(js::argument(args, 0));
                return js::Value::undefined();
            });
    }
    {
        // ScriptProcessorNode: made only by createScriptProcessor.
        js::Object* p = define_interface(in, "ScriptProcessorNode", in.prototype("AudioNode"));
        define_getter(in, *p, "bufferSize", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<AudioNodeObject*> const n = this_as<AudioNodeObject>(interp, this_value);
            return n ? std::optional(js::Value::number(static_cast<wa::ScriptProcessorNode*>((*n)->node.get())->buffer_size)) : std::nullopt;
        });
        static constexpr std::string_view handlers[] = { "audioprocess" };
        define_event_handlers(in, *p, handlers);
        js::Object* event = define_interface(in, "AudioProcessingEvent", in.prototype("Event"));
        (void)event;
    }
}

// --- MediaStreams in and out of a graph (§1.24 to §1.26) ----------------------------------------

// Plays a track into the graph as it comes. Recorded sound arrives in
// pieces and the graph asks for it in smaller ones: a little is let gather
// before it is played, and again after it has run dry.
class TrackSourceNode final : public wa::Node {
public:
    TrackSourceNode(wa::Graph& graph, std::shared_ptr<TrackSound> sound)
        : Node(graph, 0, 1)
        , m_channels(std::clamp(sound->from->channels(), 1u, 2u))
        , m_listener(std::move(sound), static_cast<unsigned>(graph.sample_rate()), m_channels)
        , m_gather(static_cast<std::size_t>(graph.sample_rate() / 50))
    {
    }

protected:
    void process(std::vector<wa::Bus> const&, std::vector<wa::Bus>& outputs, std::int64_t) override
    {
        wa::Bus& out = outputs[0];
        out.assign(m_channels, {});
        std::size_t const ready = m_listener.ready();
        if (!m_playing && ready < m_gather)
            return;
        m_playing = ready >= static_cast<std::size_t>(wa::quantum);
        if (!m_playing)
            return;
        std::array<float, static_cast<std::size_t>(wa::quantum) * 2> frames {};
        m_listener.add_to(std::span(frames).first(static_cast<std::size_t>(wa::quantum) * m_channels));
        for (std::size_t i = 0; i < static_cast<std::size_t>(wa::quantum); ++i) {
            for (unsigned c = 0; c < m_channels; ++c)
                out[c][i] = frames[i * m_channels + c];
        }
    }

private:
    unsigned m_channels;
    TrackListener m_listener;
    std::size_t m_gather;
    bool m_playing = false;
};

// What a graph plays into a MediaStreamAudioDestinationNode, as a
// microphone for the node's track.
class GraphMicrophone final : public platform::Microphone {
public:
    GraphMicrophone(unsigned rate, unsigned channels)
        : m_rate(rate)
        , m_channels(channels)
        , m_ring(std::size_t { rate } * channels)
    {
    }
    unsigned rate() const override { return m_rate; }
    unsigned channels() const override { return m_channels; }
    std::uint64_t recorded() const override
    {
        std::lock_guard const lock(m_mutex);
        return m_recorded;
    }
    std::size_t read(std::uint64_t& at, std::span<float> interleaved) override
    {
        std::lock_guard const lock(m_mutex);
        if (at + m_rate < m_recorded)
            at = m_recorded - m_rate;
        at = std::min(at, m_recorded);
        std::size_t const frames = std::min<std::size_t>(m_recorded - at, interleaved.size() / m_channels);
        for (std::size_t i = 0; i < frames; ++i, ++at) {
            for (unsigned c = 0; c < m_channels; ++c)
                interleaved[i * m_channels + c] = m_ring[(at % m_rate) * m_channels + c];
        }
        return frames;
    }
    bool ok() const override { return true; }
    void record(wa::Bus const& bus)
    {
        std::lock_guard const lock(m_mutex);
        for (std::size_t i = 0; i < static_cast<std::size_t>(wa::quantum); ++i, ++m_recorded) {
            for (unsigned c = 0; c < m_channels; ++c)
                m_ring[(m_recorded % m_rate) * m_channels + c] = c < bus.size() ? bus[c][i] : 0.0F;
        }
    }

private:
    unsigned m_rate;
    unsigned m_channels;
    mutable std::mutex m_mutex;
    std::vector<float> m_ring;
    std::uint64_t m_recorded = 0; // frames
};

class StreamDestinationNode final : public wa::Node {
public:
    explicit StreamDestinationNode(wa::Graph& graph)
        : Node(graph, 1, 0)
        , microphone(std::make_shared<GraphMicrophone>(static_cast<unsigned>(graph.sample_rate()), 2))
    {
        count_mode = wa::CountMode::Explicit;
    }
    std::shared_ptr<GraphMicrophone> microphone;
    bool pulled_alone() const override { return true; }

protected:
    void process(std::vector<wa::Bus> const& inputs, std::vector<wa::Bus>&, std::int64_t) override { microphone->record(inputs[0]); }
};

Native build_track_source(Realm::Internals& in, AudioContextObject& context, MediaStreamTrackObject& track, js::Value const& stream, std::string_view interface)
{
    if (track.video)
        return in.throw_dom_exception("InvalidStateError", "The track is not an audio track.");
    std::shared_ptr<TrackSound> sound = track.sound;
    if (!sound) {
        // An ended track: a source that has nothing more to say.
        sound = std::make_shared<TrackSound>();
        sound->from = std::make_shared<GraphMicrophone>(static_cast<unsigned>(context.core->graph->sample_rate()), 1);
    }
    js::Interpreter::Roots const roots(in.interpreter);
    auto native = std::make_shared<TrackSourceNode>(*context.core->graph, std::move(sound));
    AudioNodeObject* const node = wrap_node(in, context, native, NodeKind::StreamSource, interface);
    in.interpreter.root(js::Value::object(node));
    node->stream = stream;
    // Heard for as long as the track lives, whether or not the page keeps
    // hold of the node or of the track.
    if (!track.ended)
        node->playing = std::make_unique<js::Persistent>(in.interpreter.heap(), js::Value::object(&track));
    return js::Value::object(node);
}

Native build_stream_source(Realm::Internals& in, AudioContextObject& context, js::Value const& given)
{
    auto* const stream = value_as<MediaStreamObject>(given);
    if (!stream)
        return in.interpreter.throw_type_error("The mediaStream is not of type 'MediaStream'.");
    // The first of its audio tracks by their ids (§1.24.1).
    MediaStreamTrackObject* first = nullptr;
    for (MediaStreamTrackObject* const track : stream->tracks) {
        if (!track->video && (!first || track->id < first->id))
            first = track;
    }
    if (!first)
        return in.throw_dom_exception("InvalidStateError", "The MediaStream has no audio track.");
    return build_track_source(in, context, *first, given, "MediaStreamAudioSourceNode");
}

Native build_stream_destination(Realm::Internals& in, AudioContextObject& context, js::Value const& options)
{
    js::Interpreter::Roots const roots(in.interpreter);
    auto native = std::make_shared<StreamDestinationNode>(*context.core->graph);
    AudioNodeObject* const node = wrap_node(in, context, native, NodeKind::StreamDestination, "MediaStreamAudioDestinationNode");
    in.interpreter.root(js::Value::object(node));
    if (!apply_node_options(in, *node, options))
        return std::nullopt;
    MediaStreamTrackObject* const track = new_media_track(in, false, "MediaStreamAudioDestinationNode");
    in.interpreter.root(js::Value::object(track));
    track->sound = std::make_shared<TrackSound>();
    track->sound->from = native->microphone;
    node->stream = js::Value::object(new_media_stream(in, { track }));
    return js::Value::object(node);
}

std::optional<js::Value> required_member(js::Interpreter& interp, js::Value const& options, std::string_view name)
{
    if (!options.is_object())
        return interp.throw_type_error("The options are required.");
    return interp.get(options, name);
}

void install_stream_nodes(Realm::Internals& in, js::Object& realtime)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* const source = define_interface(
        in, "MediaStreamAudioSourceNode", in.prototype("AudioNode"),
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            std::optional<AudioContextObject*> const context = context_argument(internals_of(interp), js::argument(args, 0));
            std::optional<js::Value> const stream = context ? required_member(interp, js::argument(args, 1), "mediaStream") : std::nullopt;
            return stream ? build_stream_source(internals_of(interp), **context, *stream) : std::nullopt;
        },
        2);
    js::Object* const track_source = define_interface(
        in, "MediaStreamTrackAudioSourceNode", in.prototype("AudioNode"),
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<AudioContextObject*> const context = context_argument(internals, js::argument(args, 0));
            std::optional<js::Value> const given = context ? required_member(interp, js::argument(args, 1), "mediaStreamTrack") : std::nullopt;
            if (!given)
                return std::nullopt;
            auto* const track = value_as<MediaStreamTrackObject>(*given);
            if (!track)
                return interp.throw_type_error("The mediaStreamTrack is not of type 'MediaStreamTrack'.");
            return build_track_source(internals, **context, *track, js::Value::null(), "MediaStreamTrackAudioSourceNode");
        },
        2);
    static_cast<void>(track_source);
    js::Object* const destination = define_interface(
        in, "MediaStreamAudioDestinationNode", in.prototype("AudioNode"),
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            std::optional<AudioContextObject*> const context = context_argument(internals_of(interp), js::argument(args, 0));
            return context ? build_stream_destination(internals_of(interp), **context, js::argument(args, 1)) : std::nullopt;
        },
        1);
    for (auto const& [proto, name] : { std::pair { source, "mediaStream" }, std::pair { destination, "stream" } }) {
        define_getter(in, *proto, name, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<AudioNodeObject*> const node = this_as<AudioNodeObject>(interp, this_value);
            return node ? std::optional((*node)->stream) : std::nullopt;
        });
    }
    define_operation(interpreter, realtime, "createMediaStreamSource", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<AudioContextObject*> const context = this_as<AudioContextObject>(interp, this_value);
        return context ? build_stream_source(internals_of(interp), **context, js::argument(args, 0)) : std::nullopt;
    });
    define_operation(interpreter, realtime, "createMediaStreamTrackSource", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<AudioContextObject*> const context = this_as<AudioContextObject>(interp, this_value);
        if (!context)
            return std::nullopt;
        auto* const track = value_as<MediaStreamTrackObject>(js::argument(args, 0));
        if (!track)
            return interp.throw_type_error("Failed to execute 'createMediaStreamTrackSource' on 'AudioContext': parameter 1 is not of type 'MediaStreamTrack'.");
        return build_track_source(internals_of(interp), **context, *track, js::Value::null(), "MediaStreamTrackAudioSourceNode");
    });
    define_operation(interpreter, realtime, "createMediaStreamDestination", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<AudioContextObject*> const context = this_as<AudioContextObject>(interp, this_value);
        return context ? build_stream_destination(internals_of(interp), **context, js::Value::undefined()) : std::nullopt;
    });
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
    context->core->listener = std::make_unique<wa::Listener>(*context->core->graph);
    context->core->remote = in.agent.remote_tasks;
    context->core->alive = in.alive;
    AudioNodeObject* destination = make_node(in, *context, NodeKind::Destination, "AudioDestinationNode");
    context->destination = js::Value::object(destination);
    {
        std::lock_guard const lock(context->core->graph->mutex());
        context->core->graph->set_destination(destination->node);
    }
    auto* listener = interp.heap().allocate<AudioListenerObject>(in.prototype("AudioListener"));
    interp.root(js::Value::object(listener)); // its params are made next, and may collect
    listener->context = context;
    wa::Listener& l = *context->core->listener;
    for (wa::Param* p : { &l.position_x, &l.position_y, &l.position_z, &l.forward_x, &l.forward_y, &l.forward_z, &l.up_x, &l.up_y, &l.up_z }) {
        auto* param = interp.heap().allocate<AudioParamObject>(in.prototype("AudioParam"));
        param->owner = listener;
        param->context = context;
        param->param = p;
        listener->params.push_back(js::Value::object(param));
    }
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
        core.device_room = core.device ? core.device->writable_frames() : 0;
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
    js::Object* listener_proto = define_interface(in, "AudioListener", in.prototype("Object"));
    {
        static constexpr char const* names[] = { "positionX", "positionY", "positionZ", "forwardX", "forwardY", "forwardZ", "upX", "upY", "upZ" };
        for (std::size_t i = 0; i < 9; ++i) {
            define_getter(in, *listener_proto, names[i], [i](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<AudioListenerObject*> const l = this_as<AudioListenerObject>(interp, this_value);
                return l ? std::optional((*l)->params[i]) : std::nullopt;
            });
        }
        // The old setPosition and setOrientation: the params' values set.
        for (int orientation = 0; orientation < 2; ++orientation) {
            define_operation(interpreter, *listener_proto, orientation ? "setOrientation" : "setPosition", orientation ? 6 : 3,
                [orientation](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                    std::optional<AudioListenerObject*> const l = this_as<AudioListenerObject>(interp, this_value);
                    if (!l)
                        return std::nullopt;
                    std::size_t const first = orientation ? 3 : 0;
                    std::size_t const count = orientation ? 6 : 3;
                    std::vector<double> values;
                    for (std::size_t i = 0; i < count; ++i) {
                        std::optional<double> const v = finite_number(internals_of(interp), js::argument(args, i), "coordinate");
                        if (!v)
                            return std::nullopt;
                        values.push_back(*v);
                    }
                    std::lock_guard const lock((*l)->context->core->graph->mutex());
                    for (std::size_t i = 0; i < count; ++i)
                        value_as<AudioParamObject>((*l)->params[first + i])->param->set_value(static_cast<float>(values[i]));
                    return js::Value::undefined();
                });
        }
    }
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
    // The part-B factories: each a constructor's options from its arguments.
    struct Maker {
        char const* method;
        NodeKind kind;
        char const* first; // the option the first argument gives, if any
    };
    static constexpr Maker makers[] = { { "createDelay", NodeKind::Delay, "maxDelayTime" }, { "createStereoPanner", NodeKind::StereoPanner, nullptr },
        { "createPanner", NodeKind::Panner, nullptr }, { "createBiquadFilter", NodeKind::Biquad, nullptr }, { "createWaveShaper", NodeKind::WaveShaper, nullptr },
        { "createDynamicsCompressor", NodeKind::Compressor, nullptr }, { "createConvolver", NodeKind::Convolver, nullptr },
        { "createChannelSplitter", NodeKind::Splitter, "numberOfOutputs" }, { "createChannelMerger", NodeKind::Merger, "numberOfInputs" } };
    for (Maker const& m : makers) {
        NodeKind const kind = m.kind;
        char const* const first = m.first;
        define_operation(interpreter, *base, m.method, 0, [kind, first](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
            if (!c)
                return std::nullopt;
            js::Interpreter::Roots const roots(interp);
            js::Object* options = interp.new_object();
            interp.root(js::Value::object(options));
            if (first && !args.empty() && !args[0].is_undefined())
                options->put(interp.key(first), args[0], js::Enumerable);
            return build_node(internals, **c, kind, js::Value::object(options));
        });
    }
    define_operation(interpreter, *base, "createIIRFilter", 2, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
        if (!c)
            return std::nullopt;
        js::Interpreter::Roots const roots(interp);
        js::Object* options = interp.new_object();
        interp.root(js::Value::object(options));
        options->put(interp.key("feedforward"), js::argument(args, 0), js::Enumerable);
        options->put(interp.key("feedback"), js::argument(args, 1), js::Enumerable);
        return build_node(internals, **c, NodeKind::IIRFilter, js::Value::object(options));
    });
    define_operation(interpreter, *base, "createScriptProcessor", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<AudioContextObject*> const c = this_as<AudioContextObject>(interp, this_value);
        if (!c)
            return std::nullopt;
        double size = 0, ins = 2, outs = 2;
        for (std::size_t i = 0; i < 3 && i < args.size(); ++i) {
            if (args[i].is_undefined())
                continue;
            std::optional<double> const v = interp.to_number(args[i]);
            if (!v)
                return std::nullopt;
            (i == 0 ? size : i == 1 ? ins : outs) = *v;
        }
        if (size == 0)
            size = 1024;
        int const s = static_cast<int>(size);
        if (s < 256 || s > 16384 || (s & (s - 1)) != 0)
            return internals.throw_dom_exception("IndexSizeError", "The buffer size must be a power of two from 256 to 16384.");
        if (ins < 0 || ins > 32 || outs < 0 || outs > 32 || (ins == 0 && outs == 0))
            return internals.throw_dom_exception("IndexSizeError", "The channel counts are out of range.");
        auto native = std::make_shared<wa::ScriptProcessorNode>(*(*c)->core->graph, s, static_cast<int>(ins), static_cast<int>(outs));
        AudioNodeObject* node = wrap_node(internals, **c, native, NodeKind::ScriptProcessor, "ScriptProcessorNode");
        wire_script_processor(internals, *node);
        return js::Value::object(node);
    });
    define_getter(in, *base, "renderQuantumSize", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        if (!this_as<AudioContextObject>(interp, this_value))
            return std::nullopt;
        return js::Value::number(wa::quantum);
    });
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
        std::weak_ptr<bool> const alive = internals.alive;
        Realm::Internals* in_ptr = &internals;
        // Decoded off the page's thread where there is a loop to come back to
        // (Interpreter::run_off_thread), and in place where there is none.
        struct Decoding {
            std::string error;
            std::optional<media::DecodedAudio> audio;
        };
        auto const result = std::make_shared<Decoding>();
        std::function<void()> work = [bytes, rate, result] {
            std::optional<media::DecodedAudio> decoded = media::decode_audio_file(*bytes, result->error);
            // Longer than the arrays of an AudioBuffer can be (2 GiB of
            // floats): refused before the work of making it.
            if (decoded && !decoded->channels.empty()
                && static_cast<double>(decoded->channels.front().size()) * static_cast<double>(rate) / decoded->sample_rate > 536870912.0) {
                result->error = "the audio is too long at this sample rate";
                return;
            }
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
            result->audio = std::move(decoded);
        };
        std::function<void()> done = [pending, result, alive, in_ptr] {
            if (alive.expired())
                return;
            in_ptr->post_task([pending, result, in_ptr] {
                Realm::Internals& realm = *in_ptr;
                Realm::Internals::Entry const entry(realm);
                js::Interpreter& i = realm.interpreter;
                js::Interpreter::Roots const roots(i);
                if (!result->audio) {
                    js::Value const reason = dom_exception_value(realm, "EncodingError", "Unable to decode audio data: " + result->error);
                    i.root(reason);
                    js::Value const arguments[] = { reason };
                    if (pending->failure.value().is_object())
                        realm.call_reporting(pending->failure.value(), js::Value::undefined(), arguments, "decodeAudioData");
                    realm.call_reporting(pending->reject.value(), js::Value::undefined(), arguments, "decodeAudioData");
                    return;
                }
                media::DecodedAudio const& audio = *result->audio;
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
            });
        };
        if (interp.run_off_thread) {
            interp.run_off_thread(std::move(work), std::move(done));
        } else {
            work();
            done();
        }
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
            // after the reader acted on the page or let it use a camera or a
            // microphone, it runs; else it waits for resume() after a click.
            int const said = internals.hooks.site_permission ? internals.hooks.site_permission("autoplay") : 0;
            bool const allowed = said != 0 ? said > 0 : has_sticky_activation(internals) || is_capturing(internals);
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
        return c ? std::optional(js::Value::number(static_cast<double>(ContextCore::ahead) / (*c)->core->graph->sample_rate())) : std::nullopt;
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

    install_stream_nodes(in, *realtime);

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
            for (auto const& [resolve, reject] : taken) {
                i.root(resolve);
                i.root(reject);
            }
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
    install_more_nodes(in);
    install_buffers(in);
    install_contexts(in);
}

}
