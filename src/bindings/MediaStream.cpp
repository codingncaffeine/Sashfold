#include "bindings/MediaStream.h"

// Media Capture and Streams (https://w3c.github.io/mediacapture-main/):
// MediaStream and its tracks, navigator.mediaDevices with getUserMedia() and
// getDisplayMedia(), and what a page may know of the machine's cameras and
// microphones; and the Permissions API, whose camera and microphone these
// are. The devices are the host's (platform/Capture.h) and so is the
// question put to the reader (HostHooks::ask_capture): nothing is opened
// before they have said yes.

#include "media/VoiceMicrophone.h"
#include "core/Base64.h"
#include "crypto/Hmac.h"
#include "crypto/Sha2.h"
#include "js/Runtime.h"
#include "platform/Random.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

namespace sashfold::bindings {

using media::Candidate;
using media::Choice;
using media::Constraint;
using media::Constraints;
using media::ConstraintSet;
using media::Domain;
using media::Property;
using media::PropertyInfo;
using media::PropertyType;
using media::Setting;
using media::Settings;
using platform::CaptureDevice;

namespace {

// The longest name a page may ask a device by (§11.3): past it, no device
// can have the name, and there is no use in looking.
constexpr std::size_t longest_text = 500;

template<typename T>
std::optional<T*> this_as(js::Interpreter& interp, js::Value const& this_value)
{
    if (this_value.is_object()) {
        if (auto* const found = dynamic_cast<T*>(this_value.as_object()))
            return found;
    }
    return interp.throw_type_error("Illegal invocation");
}

template<typename T>
T* value_as(js::Value const& value)
{
    return value.is_object() ? dynamic_cast<T*>(value.as_object()) : nullptr;
}

js::Value list_of(js::Interpreter& interp, std::vector<js::Value> const& values)
{
    js::Interpreter::Roots const roots(interp);
    for (js::Value const& value : values)
        interp.root(value);
    js::Object* const list = interp.new_array();
    interp.root(js::Value::object(list));
    for (std::size_t i = 0; i < values.size(); ++i)
        static_cast<void>(interp.create_data_property(*list, interp.key(std::to_string(i)), values[i], false));
    return js::Value::object(list);
}

void set_member(Realm::Internals& in, js::Object& object, std::string_view name, js::Value const& value)
{
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(value);
    object.put(in.interpreter.key(name), value, js::default_attributes);
}

void fire(Realm::Internals& in, js::Object* target, std::string_view type)
{
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(target));
    EventObject* const event = in.new_event("Event", type, false, false);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    in.dispatch(*event, target);
}

std::string random_key()
{
    std::array<std::uint8_t, 32> bytes {};
    platform::fill_random(bytes);
    return std::string(bytes.begin(), bytes.end());
}

// A name nobody can turn back into what it was made from without the key.
std::string named(std::string const& key, std::string const& text)
{
    auto const bytes = [](std::string const& from) {
        return std::span<std::uint8_t const>(reinterpret_cast<std::uint8_t const*>(from.data()), from.size());
    };
    crypto::Sha256::Digest const digest = crypto::Hmac<crypto::Sha256>::mac(bytes(key), bytes(text));
    std::string name;
    for (std::uint8_t const byte : digest) {
        name += "0123456789abcdef"[byte >> 4];
        name += "0123456789abcdef"[byte & 15];
    }
    return name;
}

// deviceId (§9.2.1): the same for an origin as long as its data is kept,
// and no two origins given the same. The page around a frame is in it too,
// so that a frame in many sites cannot tell that they have one reader.
std::string device_id(Realm::Internals& in, CaptureDevice const& device)
{
    Realm::Internals& top = top_of(in);
    std::string const origin = in.origin_url.serialize_origin() + " " + top.origin_url.serialize_origin();
    std::string salt = in.hooks.capture_salt ? in.hooks.capture_salt(origin) : std::string();
    if (salt.empty()) {
        if (top.capture_secret.empty())
            top.capture_secret = random_key();
        salt = top.capture_secret;
    }
    return named(salt, origin + " " + std::to_string(static_cast<int>(device.kind)) + " " + device.id);
}

// groupId: the same for the devices of one piece of hardware, and different
// for every document.
std::string group_id(Realm::Internals& in, CaptureDevice const& device)
{
    if (in.capture_group_key.empty())
        in.capture_group_key = random_key();
    return named(in.capture_group_key, device.group.empty() ? std::to_string(static_cast<int>(device.kind)) + " " + device.id : device.group);
}

// An answer that may be given on any thread, once: carried to the page's
// own, and to nobody when the document has gone by then. What is to be done
// with it stays here, since it may hold things of the page's.
template<typename... Values>
std::function<void(Values...)> carried(Realm::Internals& in, std::function<void(Values...)> done)
{
    std::uint64_t const id = in.next_capture_answer++;
    in.capture_answers[id] = std::make_shared<std::function<void(Values...)>>(std::move(done));
    return [remote = in.agent.remote_tasks, alive = std::weak_ptr<bool>(in.alive), target = &in, id](Values... values) {
        auto arrived = [alive, target, id, held = std::make_tuple(std::move(values)...)] {
            if (alive.expired())
                return;
            auto const waiting = target->capture_answers.find(id);
            if (waiting == target->capture_answers.end())
                return;
            auto const then = std::static_pointer_cast<std::function<void(Values...)>>(waiting->second);
            target->capture_answers.erase(waiting);
            std::apply(*then, held);
        };
        std::function<void()> wake;
        {
            std::lock_guard<std::mutex> const lock(remote->mutex);
            remote->tasks.push_back(std::move(arrived));
            wake = remote->wake;
        }
        if (wake)
            wake();
    };
}

using ListAnswer = std::function<void(std::vector<CaptureDevice>)>;
using CameraAnswer = std::function<void(std::shared_ptr<platform::Camera>, std::string)>;
using MicrophoneAnswer = std::function<void(std::shared_ptr<platform::Microphone>, std::string)>;

// --- What a page may use ------------------------------------------------------------------------

enum class Permission { Prompt,
    Granted,
    Denied };

bool live_device_track(Realm::Internals& in, CaptureDevice::Kind kind)
{
    return std::any_of(in.media_tracks.begin(), in.media_tracks.end(), [kind](js::Object* object) {
        auto const& track = *static_cast<MediaStreamTrackObject*>(object);
        return track.device && track.device->kind == kind;
    });
}

Permission permission_for(Realm::Internals& in, std::string_view name)
{
    if (!secure_context(in) || !feature_enabled(in, name) || !in.hooks.capture)
        return Permission::Denied;
    int const said = in.hooks.site_permission ? in.hooks.site_permission(name) : 0;
    if (said != 0)
        return said > 0 ? Permission::Granted : Permission::Denied;
    return in.hooks.ask_capture ? Permission::Prompt : Permission::Denied;
}

Permission permission_for(Realm::Internals& in, CaptureDevice::Kind kind)
{
    return permission_for(in, kind == CaptureDevice::Kind::Camera ? "camera" : "microphone");
}

// Whether the document has the reader's eyes: only a page that is seen may
// look for devices or open one.
bool in_view(Realm::Internals& in) { return !in.unloading && !in.discarded && in.page_visible(); }

void when_seen(Realm::Internals& in, std::function<void()> then)
{
    if (in_view(in))
        then();
    else
        in.waiting_to_be_seen.push_back(std::move(then));
}

// Tells the host what the whole page records now, when that has changed.
// Each document counts for itself with the page's own, so that one that is
// going needs none of the others.
void report_use(Realm::Internals& in)
{
    CaptureUse mine;
    mine.camera = live_device_track(in, CaptureDevice::Kind::Camera);
    mine.microphone = live_device_track(in, CaptureDevice::Kind::Microphone);
    mine.display = live_device_track(in, CaptureDevice::Kind::Display);
    if (mine == in.capture_use)
        return;
    CaptureUse const before = std::exchange(in.capture_use, mine);
    Realm::Internals& top = top_of(in);
    auto const said = [&top] { return CaptureUse { top.capturing[0] > 0, top.capturing[1] > 0, top.capturing[2] > 0 }; };
    CaptureUse const page_before = said();
    top.capturing[0] += mine.camera - before.camera;
    top.capturing[1] += mine.microphone - before.microphone;
    top.capturing[2] += mine.display - before.display;
    if (said() != page_before && top.hooks.capture_changed)
        top.hooks.capture_changed(said());
}

// --- Constraints between script and engine (§11) ------------------------------------------------

double clamped_unsigned_long(double number)
{
    // WebIDL §3.3.6, [Clamp]: NaN is 0, and halves go to the even number.
    if (std::isnan(number))
        return 0;
    return std::nearbyint(std::clamp(number, 0.0, 4294967295.0));
}

std::optional<double> read_number(js::Interpreter& interp, js::Value const& value, PropertyType type)
{
    std::optional<double> const number = interp.to_number(value);
    if (!number)
        return std::nullopt;
    if (type == PropertyType::Integer)
        return clamped_unsigned_long(*number);
    if (!std::isfinite(*number))
        return interp.throw_type_error("The provided double value is non-finite.");
    return *number;
}

// A string, a list of strings or a boolean, as the property has it.
bool read_choices(Realm::Internals& in, js::Value const& value, PropertyType type, std::vector<Choice>& into, bool& is_list)
{
    js::Interpreter& interp = in.interpreter;
    if (type == PropertyType::Boolean || (type == PropertyType::BooleanOrText && value.is_boolean())) {
        into.emplace_back(js::Interpreter::to_boolean(value));
        return true;
    }
    if (type == PropertyType::Text && value.is_object()) {
        std::optional<js::Value> const iterator = interp.get_method(value, js::PropertyKey::symbol(interp.atoms().symbol_iterator));
        if (!iterator)
            return false;
        if (!iterator->is_undefined()) {
            js::Interpreter::Roots const roots(interp);
            std::optional<std::vector<js::Value>> const items = interp.iterable_to_list(value);
            if (!items)
                return false;
            for (js::Value const& item : *items)
                interp.root(item);
            is_list = true;
            for (js::Value const& item : *items) {
                std::optional<std::string> text = in.to_utf8(item);
                if (!text)
                    return false;
                into.emplace_back(std::move(*text));
            }
            return true;
        }
    }
    std::optional<std::string> text = in.to_utf8(value);
    if (!text)
        return false;
    into.emplace_back(std::move(*text));
    return true;
}

bool read_constraint(Realm::Internals& in, js::Value const& value, PropertyInfo const& info, Constraint& into)
{
    js::Interpreter& interp = in.interpreter;
    into.property = info.property;
    bool const ranged = info.type == PropertyType::Integer || info.type == PropertyType::Number;
    bool dictionary = value.is_object() || value.is_null();
    if (dictionary && value.is_object() && info.type == PropertyType::Text) {
        std::optional<js::Value> const iterator = interp.get_method(value, js::PropertyKey::symbol(interp.atoms().symbol_iterator));
        if (!iterator)
            return false;
        dictionary = iterator->is_undefined();
    }
    if (!dictionary) {
        into.bare = true;
        if (!ranged)
            return read_choices(in, value, info.type, into.ideal_of, into.ideal_list);
        into.ideal = read_number(interp, value, info.type);
        return into.ideal.has_value();
    }
    if (value.is_null())
        return true;
    // The range's own members come before those its subclass adds (WebIDL §3.2.17).
    static constexpr std::string_view range_names[] = { "max", "min", "exact", "ideal" };
    std::optional<double>* const range_slots[] = { &into.max, &into.min, &into.exact, &into.ideal };
    for (std::size_t i = ranged ? 0 : 2; i < 4; ++i) {
        std::optional<js::Value> const member = interp.get(value, range_names[i]);
        if (!member)
            return false;
        if (member->is_undefined())
            continue;
        js::Interpreter::Roots const roots(interp);
        interp.root(*member);
        if (ranged) {
            *range_slots[i] = read_number(interp, *member, info.type);
            if (!*range_slots[i])
                return false;
        } else if (!read_choices(in, *member, info.type, i == 2 ? into.exact_of : into.ideal_of, i == 2 ? into.exact_list : into.ideal_list)) {
            return false;
        }
    }
    return true;
}

bool read_set(Realm::Internals& in, js::Value const& value, ConstraintSet& into)
{
    js::Interpreter& interp = in.interpreter;
    if (!value.is_object())
        return true;
    for (PropertyInfo const& info : media::properties()) {
        std::optional<js::Value> const member = interp.get(value, info.name);
        if (!member)
            return false;
        if (member->is_undefined())
            continue;
        js::Interpreter::Roots const roots(interp);
        interp.root(*member);
        Constraint constraint;
        if (!read_constraint(in, *member, info, constraint))
            return false;
        into.push_back(std::move(constraint));
    }
    return true;
}

// A MediaTrackConstraints dictionary; nothing when it threw.
std::optional<Constraints> read_constraints(Realm::Internals& in, js::Value const& value)
{
    js::Interpreter& interp = in.interpreter;
    Constraints constraints;
    if (value.is_nullish())
        return constraints;
    if (!value.is_object())
        return interp.throw_type_error("The provided value is not of type 'MediaTrackConstraints'.");
    if (!read_set(in, value, constraints.basic))
        return std::nullopt;
    std::optional<js::Value> const advanced = interp.get(value, "advanced");
    if (!advanced)
        return std::nullopt;
    if (advanced->is_undefined())
        return constraints;
    js::Interpreter::Roots const roots(interp);
    interp.root(*advanced);
    if (!advanced->is_object())
        return interp.throw_type_error("The 'advanced' member of 'MediaTrackConstraints' is not a sequence.");
    std::optional<std::vector<js::Value>> const sets = interp.iterable_to_list(*advanced);
    if (!sets)
        return std::nullopt;
    for (js::Value const& set : *sets)
        interp.root(set);
    for (js::Value const& set : *sets) {
        if (!set.is_nullish() && !set.is_object())
            return interp.throw_type_error("A value in 'advanced' is not of type 'MediaTrackConstraintSet'.");
        ConstraintSet read;
        if (!read_set(in, set, read))
            return std::nullopt;
        constraints.advanced.push_back(std::move(read));
    }
    return constraints;
}

js::Value choice_value(Realm::Internals& in, Choice const& choice)
{
    if (bool const* const flag = std::get_if<bool>(&choice))
        return js::Value::boolean(*flag);
    return in.string(std::get<std::string>(choice));
}

js::Value choices_value(Realm::Internals& in, std::vector<Choice> const& choices, bool as_list)
{
    if (!as_list && choices.size() == 1)
        return choice_value(in, choices.front());
    js::Interpreter::Roots const roots(in.interpreter);
    std::vector<js::Value> values;
    for (Choice const& choice : choices)
        values.push_back(in.interpreter.root(choice_value(in, choice)));
    return list_of(in.interpreter, values);
}

js::Value set_value(Realm::Internals& in, ConstraintSet const& set, js::Object& into)
{
    js::Interpreter& interp = in.interpreter;
    for (Constraint const& c : set) {
        std::string_view const name = media::info_of(c.property).name;
        if (c.bare) {
            set_member(in, into, name, c.ideal ? js::Value::number(*c.ideal) : choices_value(in, c.ideal_of, c.ideal_list));
            continue;
        }
        js::Interpreter::Roots const roots(interp);
        js::Object* const members = interp.new_object();
        interp.root(js::Value::object(members));
        for (auto const& [member, number] : { std::pair { "max", c.max }, std::pair { "min", c.min }, std::pair { "exact", c.exact }, std::pair { "ideal", c.ideal } }) {
            if (number)
                set_member(in, *members, member, js::Value::number(*number));
        }
        if (!c.exact_of.empty() || c.exact_list)
            set_member(in, *members, "exact", choices_value(in, c.exact_of, c.exact_list));
        if (!c.ideal_of.empty() || c.ideal_list)
            set_member(in, *members, "ideal", choices_value(in, c.ideal_of, c.ideal_list));
        set_member(in, into, name, js::Value::object(members));
    }
    return js::Value::object(&into);
}

js::Value constraints_value(Realm::Internals& in, Constraints const& constraints)
{
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    js::Object* const value = interp.new_object();
    interp.root(js::Value::object(value));
    set_value(in, constraints.basic, *value);
    if (!constraints.advanced.empty()) {
        std::vector<js::Value> sets;
        for (ConstraintSet const& set : constraints.advanced) {
            js::Object* const one = interp.new_object();
            interp.root(js::Value::object(one));
            sets.push_back(set_value(in, set, *one));
        }
        set_member(in, *value, "advanced", list_of(interp, sets));
    }
    return js::Value::object(value);
}

js::Value settings_value(Realm::Internals& in, MediaStreamTrackObject const& track)
{
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    js::Object* const value = interp.new_object();
    interp.root(js::Value::object(value));
    for (PropertyInfo const& info : media::properties()) {
        std::optional<Setting> const& setting = track.settings[info.property];
        if (!setting)
            continue;
        if (double const* const number = std::get_if<double>(&*setting))
            set_member(in, *value, info.name, js::Value::number(*number));
        else if (bool const* const flag = std::get_if<bool>(&*setting))
            set_member(in, *value, info.name, js::Value::boolean(*flag));
        else
            set_member(in, *value, info.name, in.string(std::get<std::string>(*setting)));
    }
    // What a shared screen says of itself (Screen Capture §5.4).
    if (track.video && track.device && track.device->kind == CaptureDevice::Kind::Display) {
        set_member(in, *value, "displaySurface", in.string("monitor"));
        set_member(in, *value, "logicalSurface", js::Value::boolean(false));
        set_member(in, *value, "cursor", in.string("always"));
    }
    return js::Value::object(value);
}

// Everything the candidates of one device allow between them (§11.1).
js::Value capabilities_value(Realm::Internals& in, std::vector<Candidate> const& candidates, bool video)
{
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    js::Object* const value = interp.new_object();
    interp.root(js::Value::object(value));
    for (PropertyInfo const& info : media::properties()) {
        if (video ? !info.video : !info.audio)
            continue;
        std::optional<Domain> all;
        for (Candidate const& candidate : candidates) {
            std::optional<Domain> const& domain = candidate[info.property];
            if (!domain)
                continue;
            if (!all) {
                all = domain;
                continue;
            }
            all->min = std::min(all->min, domain->min);
            all->max = std::max(all->max, domain->max);
            for (Choice const& choice : domain->any) {
                if (std::find(all->any.begin(), all->any.end(), choice) == all->any.end())
                    all->any.push_back(choice);
            }
        }
        if (!all) {
            // A camera that does not say which way it faces says so with an empty list.
            if (info.property == Property::FacingMode && !candidates.empty())
                set_member(in, *value, info.name, list_of(interp, {}));
            continue;
        }
        if (info.type == PropertyType::Integer || info.type == PropertyType::Number) {
            js::Interpreter::Roots const inner(interp);
            js::Object* const range = interp.new_object();
            interp.root(js::Value::object(range));
            set_member(in, *range, "max", js::Value::number(all->max));
            set_member(in, *range, "min", js::Value::number(all->min));
            set_member(in, *value, info.name, js::Value::object(range));
        } else {
            bool const one = info.property == Property::DeviceId || info.property == Property::GroupId;
            set_member(in, *value, info.name, choices_value(in, all->any, !one));
        }
    }
    return js::Value::object(value);
}

// The first of the constraints that is a text no device could be named by.
std::optional<std::string_view> too_long(Constraints const& constraints)
{
    auto const check = [](ConstraintSet const& set) -> std::optional<std::string_view> {
        for (Constraint const& c : set) {
            for (std::vector<Choice> const* const list : { &c.exact_of, &c.ideal_of }) {
                for (Choice const& choice : *list) {
                    if (std::string const* const text = std::get_if<std::string>(&choice); text && text->size() > longest_text)
                        return media::info_of(c.property).name;
                }
            }
        }
        return std::nullopt;
    };
    if (std::optional<std::string_view> const found = check(constraints.basic))
        return found;
    for (ConstraintSet const& set : constraints.advanced) {
        if (std::optional<std::string_view> const found = check(set))
            return found;
    }
    return std::nullopt;
}

// An OverconstrainedError (§11.2): a DOMException with the constraint's name.
js::Value overconstrained_error(Realm::Internals& in, std::string_view constraint, std::string_view message)
{
    js::Heap::NoCollect const guard(in.interpreter.heap());
    js::Value const error = in.make_dom_exception("OverconstrainedError", message);
    error.as_object()->set_prototype(in.prototype("OverconstrainedError"));
    error.as_object()->put(in.interpreter.key("__constraint"), in.string(constraint), 0);
    return error;
}

// How a microphone's sound is to be seen to, by its track's settings.
media::VoiceOptions voice_options(Settings const& settings)
{
    auto const wanted = [&settings](Property property) {
        std::optional<media::Setting> const& found = settings[property];
        if (!found)
            return false;
        if (bool const* const said = std::get_if<bool>(&*found))
            return *said;
        std::string const* const kind = std::get_if<std::string>(&*found);
        return kind && *kind == "all";
    };
    return { wanted(Property::EchoCancellation), wanted(Property::NoiseSuppression), wanted(Property::AutoGainControl) };
}

// --- Devices and the ways they run --------------------------------------------------------------

Domain exactly(double value) { return { value, value, {} }; }
Domain between(double low, double high) { return { low, high, {} }; }
Domain one_of(std::vector<Choice> choices) { return { 0, 0, std::move(choices) }; }

// The ways a device can run (§11.1.1): a camera in each of its modes, as it
// is or cut and scaled down from it, and a microphone in one.
void add_candidates(Realm::Internals& in, CaptureDevice const& device, std::size_t index, bool video, std::vector<Candidate>& into)
{
    Candidate common;
    common.device = index;
    if (device.kind != CaptureDevice::Kind::Display) {
        common[Property::DeviceId] = one_of({ device_id(in, device) });
        common[Property::GroupId] = one_of({ group_id(in, device) });
    }
    if (!video) {
        common[Property::ChannelCount] = between(1, device.channels);
        common[Property::SampleRate] = exactly(device.rate);
        common[Property::SampleSize] = exactly(16);
        common[Property::Latency] = exactly(device.latency + (device.voice ? media::VoiceMicrophone::latency : 0));
        if (device.voice) {
            // (What is played is taken out whoever plays it: "all". Of the
            // far ends of calls there are none to take out.)
            common[Property::EchoCancellation]
                = device.echo ? one_of({ true, false, std::string("all"), std::string("remote-only") }) : one_of({ false });
            common[Property::AutoGainControl] = one_of({ true, false });
            common[Property::NoiseSuppression] = one_of({ true, false });
        } else {
            common[Property::EchoCancellation] = one_of({ false });
            common[Property::AutoGainControl] = one_of({ false });
            common[Property::NoiseSuppression] = one_of({ false });
        }
        common[Property::VoiceIsolation] = one_of({ false });
        into.push_back(std::move(common));
        return;
    }
    if (!device.facing.empty())
        common[Property::FacingMode] = one_of({ device.facing });
    for (std::size_t i = 0; i < device.modes.size(); ++i) {
        platform::CameraMode const& mode = device.modes[i];
        Candidate as_is = common;
        as_is.mode = i;
        as_is.native_width = mode.width;
        as_is.native_height = mode.height;
        as_is.native_rate = mode.rate;
        Candidate cut = as_is;
        as_is[Property::Width] = exactly(mode.width);
        as_is[Property::Height] = exactly(mode.height);
        as_is[Property::AspectRatio] = exactly(static_cast<double>(mode.width) / mode.height);
        as_is[Property::FrameRate] = exactly(mode.rate);
        as_is[Property::ResizeMode] = one_of({ std::string("none") });
        cut[Property::Width] = between(1, mode.width);
        cut[Property::Height] = between(1, mode.height);
        cut[Property::AspectRatio] = between(1.0 / mode.height, mode.width);
        cut[Property::FrameRate] = between(1, mode.rate);
        cut[Property::ResizeMode] = one_of({ std::string("crop-and-scale") });
        into.push_back(std::move(as_is));
        into.push_back(std::move(cut));
    }
}

bool is_kind(CaptureDevice const& device, CaptureDevice::Kind kind) { return device.kind == kind; }

// The system's default device first.
void prefer_default(std::vector<CaptureDevice>& devices)
{
    std::stable_partition(devices.begin(), devices.end(), [](CaptureDevice const& device) { return device.preferred; });
}

// --- MediaDeviceInfo (§9.3) ---------------------------------------------------------------------

class MediaDeviceInfoObject final : public js::Object {
public:
    MediaDeviceInfoObject(js::Object* prototype, js::RealmRecord* realm)
        : Object(prototype, Class::Host)
        , m_realm(realm)
    {
    }
    js::RealmRecord* home_realm() const override { return m_realm; }

    std::string kind;
    std::string device_id;
    std::string label;
    std::string group_id;
    std::vector<Candidate> candidates;

private:
    js::RealmRecord* m_realm;
};

js::Value device_info(Realm::Internals& in, CaptureDevice const& device, bool exposed)
{
    auto* const info = in.interpreter.heap().allocate<MediaDeviceInfoObject>(in.prototype("InputDeviceInfo"), in.realm_record);
    bool const camera = device.kind == CaptureDevice::Kind::Camera;
    info->kind = camera ? "videoinput" : "audioinput";
    if (exposed) {
        info->label = device.label;
        info->device_id = device_id(in, device);
        info->group_id = group_id(in, device);
        add_candidates(in, device, 0, camera, info->candidates);
    }
    return js::Value::object(info);
}

// "Creating a list of device info objects" (§9.2): a document that has not
// captured learns only whether there is a microphone and whether a camera.
js::Value device_infos(Realm::Internals& in, std::vector<CaptureDevice> devices)
{
    prefer_default(devices);
    js::Interpreter::Roots const roots(in.interpreter);
    std::vector<js::Value> infos;
    for (CaptureDevice::Kind const kind : { CaptureDevice::Kind::Microphone, CaptureDevice::Kind::Camera }) {
        bool const camera = kind == CaptureDevice::Kind::Camera;
        if (!feature_enabled(in, camera ? "camera" : "microphone"))
            continue;
        bool const exposed = (camera ? in.camera_exposed : in.microphone_exposed) || live_device_track(in, kind);
        for (CaptureDevice const& device : devices) {
            if (!is_kind(device, kind))
                continue;
            infos.push_back(in.interpreter.root(device_info(in, device, exposed)));
            if (!exposed)
                break;
        }
    }
    return list_of(in.interpreter, infos);
}

std::string devices_told_apart(std::vector<CaptureDevice> const& devices)
{
    std::string all;
    for (CaptureDevice const& device : devices)
        all += std::to_string(static_cast<int>(device.kind)) + " " + device.id + "\n";
    return all;
}

// --- A promise settled later --------------------------------------------------------------------

class Pending {
public:
    Pending(Realm::Internals& in, js::PromiseCapability const& capability)
        : m_in(in)
        , m_alive(in.alive)
        , m_resolve(in.interpreter.heap(), capability.resolve)
        , m_reject(in.interpreter.heap(), capability.reject)
    {
    }

    // The document is there to be answered.
    bool wanted() const { return !m_alive.expired() && !m_in.unloading && !m_in.discarded; }
    Realm::Internals& in() const { return m_in; }

    // Both are called inside an Entry of the realm.
    void resolve(js::Value const& value) { settle(m_resolve, value); }
    void reject(js::Value const& reason) { settle(m_reject, reason); }
    void reject(std::string_view name, std::string_view message)
    {
        js::Interpreter::Roots const roots(m_in.interpreter);
        reject(m_in.interpreter.root(dom_exception_value(m_in, name, message)));
    }

private:
    void settle(js::Persistent& with, js::Value const& value)
    {
        js::Interpreter::Roots const roots(m_in.interpreter);
        js::Value const arguments[] = { m_in.interpreter.root(value) };
        m_in.call_reporting(with.value(), js::Value::undefined(), arguments, "mediaDevices");
    }

    Realm::Internals& m_in;
    std::weak_ptr<bool> m_alive;
    js::Persistent m_resolve;
    js::Persistent m_reject;
};

// The promise and what settles it; nothing when making it threw.
std::optional<std::pair<js::Value, std::shared_ptr<Pending>>> new_pending(Realm::Internals& in)
{
    js::Interpreter& interp = in.interpreter;
    std::optional<js::PromiseCapability> const capability
        = js::new_promise_capability(interp, js::Value::object(interp.intrinsics().promise_constructor));
    if (!capability)
        return std::nullopt;
    js::Interpreter::Roots const roots(interp);
    interp.root(capability->promise);
    interp.root(capability->resolve);
    interp.root(capability->reject);
    return std::pair { capability->promise, std::make_shared<Pending>(in, *capability) };
}

// --- getUserMedia() and getDisplayMedia() (§10) -------------------------------------------------

// One call, from the page's word to its stream.
class CaptureRequest : public std::enable_shared_from_this<CaptureRequest> {
public:
    struct Wanted {
        bool video = false;
        Constraints constraints;
        std::vector<CaptureDevice> devices; // those it may still choose from
        std::vector<Candidate> candidates;
        // What was chosen, and opened.
        std::optional<CaptureDevice> device;
        std::vector<Candidate> of_device;
        Settings settings;
        std::shared_ptr<platform::Camera> camera;
        std::shared_ptr<platform::Microphone> microphone;
    };

    CaptureRequest(std::shared_ptr<Pending> pending, std::vector<Wanted> wanted, bool display)
        : m_pending(std::move(pending))
        , m_wanted(std::move(wanted))
        , m_display(display)
    {
    }

    void start()
    {
        in().post_task([self = shared_from_this()] {
            when_seen(self->in(), [self] { self->find(); });
        });
    }

private:
    Realm::Internals& in() const { return m_pending->in(); }

    CaptureDevice::Kind kind_of(Wanted const& wanted) const
    {
        return m_display ? CaptureDevice::Kind::Display : wanted.video ? CaptureDevice::Kind::Camera : CaptureDevice::Kind::Microphone;
    }

    void find()
    {
        in().hooks.capture->list(carried(in(), ListAnswer([self = shared_from_this()](std::vector<CaptureDevice> devices) {
            if (!self->m_pending->wanted())
                return;
            Realm::Internals::Entry const entry(self->in());
            self->found(std::move(devices));
        })));
    }

    bool any_denied() const
    {
        return !m_display && std::any_of(m_wanted.begin(), m_wanted.end(), [this](Wanted const& wanted) {
            return permission_for(in(), kind_of(wanted)) == Permission::Denied && !live_device_track(in(), kind_of(wanted));
        });
    }

    void refuse() { m_pending->reject("NotAllowedError", "Permission denied"); }

    // The devices there are, and whether one of each kind can do as asked:
    // said before the reader is troubled with a question.
    void found(std::vector<CaptureDevice> devices)
    {
        if (any_denied())
            return refuse();
        prefer_default(devices);
        for (Wanted& wanted : m_wanted) {
            for (CaptureDevice& device : devices) {
                if (is_kind(device, kind_of(wanted)))
                    wanted.devices.push_back(device);
            }
            // A screen has no sound of its own to give: the stream is
            // without it, as the page was told it might be.
            if (m_display && !wanted.video)
                std::erase_if(wanted.devices, [](CaptureDevice const& device) { return device.sound.empty(); });
        }
        if (m_display)
            std::erase_if(m_wanted, [](Wanted const& wanted) { return !wanted.video && wanted.devices.empty(); });
        for (Wanted& wanted : m_wanted) {
            if (wanted.devices.empty())
                return m_pending->reject(m_display ? "NotAllowedError" : "NotFoundError", m_display ? "Permission denied" : "Requested device not found");
            if (!choose(wanted))
                return;
        }
        ask();
    }

    // Picks the device and the way it runs; false when the promise has been
    // rejected for want of one. (The name of what could not be met is given
    // before the reader has allowed anything: a page that asks for one
    // thing at a time learns the same from the failure alone.)
    bool choose(Wanted& wanted)
    {
        wanted.candidates.clear();
        for (std::size_t i = 0; i < wanted.devices.size(); ++i)
            add_candidates(in(), wanted.devices[i], i, wanted.video, wanted.candidates);
        std::optional<std::string_view> const text = too_long(wanted.constraints);
        media::Selection selection;
        if (!text)
            selection = media::select_settings(wanted.candidates, wanted.constraints, wanted.video);
        if (!selection.candidate) {
            js::Interpreter::Roots const roots(in().interpreter);
            m_pending->reject(in().interpreter.root(overconstrained_error(in(), text ? std::string(*text) : selection.failed, "The constraints cannot be satisfied")));
            return false;
        }
        std::size_t const device = wanted.candidates[*selection.candidate].device;
        wanted.device = wanted.devices[device];
        wanted.settings = std::move(selection.settings);
        m_modes[wanted.video] = wanted.video ? wanted.device->modes[wanted.candidates[*selection.candidate].mode] : platform::CameraMode {};
        wanted.of_device.clear();
        for (Candidate const& candidate : wanted.candidates) {
            if (candidate.device == device)
                wanted.of_device.push_back(candidate);
        }
        return true;
    }

    void ask()
    {
        CaptureAsk question;
        question.asker = in().alive;
        question.display = m_display;
        for (Wanted const& wanted : m_wanted) {
            if (m_display || live_device_track(in(), kind_of(wanted)) || permission_for(in(), kind_of(wanted)) == Permission::Granted)
                continue;
            (wanted.video ? question.camera : question.microphone) = true;
        }
        if (!question.camera && !question.microphone && !question.display)
            return open(0);
        if (!in().hooks.ask_capture)
            return refuse();
        in().hooks.ask_capture(question, carried(in(), std::function<void(std::optional<bool>)>([self = shared_from_this()](std::optional<bool> allowed) {
            if (!self->m_pending->wanted())
                return;
            Realm::Internals::Entry const entry(self->in());
            // What they said is every document's of the page to hear.
            top_of(self->in()).realm.permissions_changed();
            if (allowed.value_or(false))
                self->open(0);
            else
                self->refuse();
        })));
    }

    void open(std::size_t index)
    {
        if (index == m_wanted.size())
            return finish();
        Wanted& wanted = m_wanted[index];
        auto const opened = [self = shared_from_this(), index](std::shared_ptr<platform::Camera> camera, std::shared_ptr<platform::Microphone> microphone,
                                std::string const& error) {
            if (!self->m_pending->wanted())
                return;
            Realm::Internals::Entry const entry(self->in());
            Wanted& mine = self->m_wanted[index];
            mine.camera = std::move(camera);
            mine.microphone = std::move(microphone);
            if (mine.camera || mine.microphone)
                return self->open(index + 1);
            // Something else has it, or it is gone: the next best.
            std::erase_if(mine.devices, [&](CaptureDevice const& device) { return device.id == mine.device->id; });
            if (mine.devices.empty())
                return self->m_pending->reject("NotReadableError", error.empty() ? "The device could not be started" : error);
            if (self->choose(mine))
                self->open(index);
        };
        if (wanted.video) {
            in().hooks.capture->open_camera(wanted.device->id, m_modes[true],
                carried(in(), CameraAnswer([opened](std::shared_ptr<platform::Camera> camera, std::string error) { opened(std::move(camera), nullptr, error); })));
        } else {
            in().hooks.capture->open_microphone(m_display ? wanted.device->sound : wanted.device->id,
                carried(in(), MicrophoneAnswer([opened](std::shared_ptr<platform::Microphone> microphone, std::string error) { opened(nullptr, std::move(microphone), error); })));
        }
    }

    void finish()
    {
        js::Interpreter& interp = in().interpreter;
        js::Interpreter::Roots const roots(interp);
        std::vector<MediaStreamTrackObject*> tracks;
        for (Wanted& wanted : m_wanted) {
            if (!m_display)
                (wanted.video ? in().camera_exposed : in().microphone_exposed) = true;
            MediaStreamTrackObject* const track = new_media_track(in(), wanted.video, wanted.device->label);
            interp.root(js::Value::object(track));
            track->device = std::move(wanted.device);
            track->candidates = std::move(wanted.of_device);
            track->constraints = std::move(wanted.constraints);
            track->settings = std::move(wanted.settings);
            track->camera = std::move(wanted.camera);
            if (wanted.microphone) {
                track->sound = std::make_shared<TrackSound>();
                track->sound->from = std::move(wanted.microphone);
                if (track->device->voice)
                    track->sound->from = std::make_shared<media::VoiceMicrophone>(track->sound->from, voice_options(track->settings));
            }
            tracks.push_back(track);
        }
        MediaStreamObject* const stream = new_media_stream(in(), tracks);
        interp.root(js::Value::object(stream));
        report_use(in());
        m_pending->resolve(js::Value::object(stream));
    }

    std::shared_ptr<Pending> m_pending;
    std::vector<Wanted> m_wanted;
    bool m_display;
    platform::CameraMode m_modes[2];
};

// The audio and video members of the call's dictionary (§10.2): a boolean
// or a set of constraints each.
bool read_wanted(Realm::Internals& in, js::Value const& given, bool video, bool by_default, std::vector<CaptureRequest::Wanted>& into)
{
    js::Interpreter& interp = in.interpreter;
    std::optional<js::Value> const member = given.is_object() ? interp.get(given, video ? "video" : "audio") : std::optional(js::Value::undefined());
    if (!member)
        return false;
    CaptureRequest::Wanted wanted;
    wanted.video = video;
    if (member->is_undefined() ? by_default : !member->is_object() && js::Interpreter::to_boolean(*member)) {
        into.push_back(std::move(wanted));
        return true;
    }
    // (Null is a dictionary with nothing in it, WebIDL §3.2.23.)
    if (!member->is_object() && !member->is_null())
        return true;
    js::Interpreter::Roots const roots(interp);
    interp.root(*member);
    std::optional<Constraints> constraints = read_constraints(in, *member);
    if (!constraints)
        return false;
    wanted.constraints = std::move(*constraints);
    into.push_back(std::move(wanted));
    return true;
}

Native reject_with(Realm::Internals& in, std::string_view name, std::string_view message)
{
    return rejected_promise(in.interpreter, dom_exception_value(in, name, message));
}

bool required(Constraint const& c) { return c.min || c.max || c.exact || !c.exact_of.empty(); }

Native get_user_media(js::Interpreter& interp, js::Value const&, Args args)
{
    Realm::Internals& in = internals_of(interp);
    js::Value const given = js::argument(args, 0);
    if (!given.is_nullish() && !given.is_object())
        return interp.throw_type_error("Failed to execute 'getUserMedia' on 'MediaDevices': parameter 1 is not of type 'MediaStreamConstraints'.");
    std::vector<CaptureRequest::Wanted> wanted;
    if (!read_wanted(in, given, false, false, wanted) || !read_wanted(in, given, true, false, wanted))
        return std::nullopt;
    if (wanted.empty())
        return interp.throw_type_error("Failed to execute 'getUserMedia' on 'MediaDevices': At least one of audio and video must be requested");
    if (in.discarded || in.unloading)
        return reject_with(in, "InvalidStateError", "The document is not fully active.");
    for (CaptureRequest::Wanted const& one : wanted) {
        if (!feature_enabled(in, one.video ? "camera" : "microphone"))
            return reject_with(in, "NotAllowedError", "Permission denied");
        for (Constraint const& constraint : one.constraints.basic) {
            // The one property a device cannot be chosen by.
            if (!one.video && constraint.property == Property::VoiceIsolation && required(constraint))
                return interp.throw_type_error("Failed to execute 'getUserMedia' on 'MediaDevices': 'voiceIsolation' cannot be required.");
        }
    }
    if (!in.hooks.capture)
        return reject_with(in, "NotFoundError", "Requested device not found");
    auto pending = new_pending(in);
    if (!pending)
        return std::nullopt;
    std::make_shared<CaptureRequest>(std::move(pending->second), std::move(wanted), false)->start();
    return pending->first;
}

// Screen Capture §5.1.
Native get_display_media(js::Interpreter& interp, js::Value const&, Args args)
{
    Realm::Internals& in = internals_of(interp);
    js::Value const given = js::argument(args, 0);
    if (!given.is_nullish() && !given.is_object())
        return interp.throw_type_error("Failed to execute 'getDisplayMedia' on 'MediaDevices': parameter 1 is not of type 'DisplayMediaStreamOptions'.");
    std::vector<CaptureRequest::Wanted> wanted;
    if (!read_wanted(in, given, false, false, wanted) || !read_wanted(in, given, true, true, wanted))
        return std::nullopt;
    if (in.discarded || in.unloading)
        return reject_with(in, "InvalidStateError", "The document is not fully active.");
    if (!has_transient_activation(in))
        return reject_with(in, "InvalidStateError", "getDisplayMedia() may only be called while handling a click or a key.");
    if (wanted.empty() || !wanted.back().video)
        return interp.throw_type_error("Failed to execute 'getDisplayMedia' on 'MediaDevices': video must be requested");
    for (CaptureRequest::Wanted const& one : wanted) {
        if (!one.constraints.advanced.empty())
            return interp.throw_type_error("Failed to execute 'getDisplayMedia' on 'MediaDevices': advanced constraints are not supported");
        for (Constraint const& constraint : one.constraints.basic) {
            if (constraint.min || constraint.exact || !constraint.exact_of.empty())
                return interp.throw_type_error("Failed to execute 'getDisplayMedia' on 'MediaDevices': min and exact constraints are not supported");
        }
    }
    if (!feature_enabled(in, "display-capture") || !in.hooks.capture)
        return reject_with(in, "NotAllowedError", "Permission denied");
    auto pending = new_pending(in);
    if (!pending)
        return std::nullopt;
    std::make_shared<CaptureRequest>(std::move(pending->second), std::move(wanted), true)->start();
    return pending->first;
}

Native enumerate_devices(js::Interpreter& interp, js::Value const&, Args)
{
    Realm::Internals& in = internals_of(interp);
    // A document that is gone is never answered.
    if (in.discarded || in.unloading)
        return pending_promise(interp);
    auto pending = new_pending(in);
    if (!pending)
        return std::nullopt;
    in.post_task([held = pending->second] {
        Realm::Internals& realm = held->in();
        when_seen(realm, [held, &realm] {
            auto const answer = [held](std::vector<CaptureDevice> devices) {
                if (!held->wanted())
                    return;
                Realm::Internals& mine = held->in();
                Realm::Internals::Entry const entry(mine);
                js::Interpreter::Roots const roots(mine.interpreter);
                mine.capture_devices_seen = devices_told_apart(devices);
                held->resolve(mine.interpreter.root(device_infos(mine, std::move(devices))));
            };
            if (realm.hooks.capture)
                realm.hooks.capture->list(carried(realm, ListAnswer(answer)));
            else
                answer({});
        });
    });
    return pending->first;
}

// --- Tracks (§4.3) ------------------------------------------------------------------------------

// Tells the streams a track is in, and whoever plays them.
void tell_players(MediaStreamObject& stream)
{
    std::vector<js::Object*> const players = stream.players;
    for (js::Object* const player : players)
        media_stream_changed(player);
}

// The track is ended and its source let go of. No event: the page did it.
void stop_track(MediaStreamTrackObject& track)
{
    if (track.ended)
        return;
    track.ended = true;
    if (track.sound)
        track.sound->live = false;
    track.sound.reset();
    track.camera.reset();
    track.request_frame = nullptr;
    std::vector<MediaStreamObject*> const streams = track.streams;
    if (!track.alive.expired()) {
        std::erase(track.in.media_tracks, static_cast<js::Object*>(&track));
        report_use(track.in);
    }
    for (MediaStreamObject* const stream : streams)
        tell_players(*stream);
}

MediaStreamTrackObject* clone_track(Realm::Internals& in, MediaStreamTrackObject const& track)
{
    MediaStreamTrackObject* const copy = new_media_track(in, track.video, track.label, track.canvas ? "CanvasCaptureMediaStreamTrack" : "MediaStreamTrack");
    copy->enabled = track.enabled;
    copy->muted = track.muted;
    copy->camera = track.camera;
    copy->device = track.device;
    copy->candidates = track.candidates;
    copy->constraints = track.constraints;
    copy->settings = track.settings;
    copy->canvas = track.canvas;
    copy->request_frame = track.request_frame;
    if (track.sound) {
        copy->sound = std::make_shared<TrackSound>();
        copy->sound->from = track.sound->from;
        // (Each has its own say over how it is heard.)
        if (auto const* const voice = dynamic_cast<media::VoiceMicrophone const*>(track.sound->from.get()))
            copy->sound->from = std::make_shared<media::VoiceMicrophone>(voice->from(), voice_options(track.settings));
        copy->sound->enabled = track.enabled;
    }
    if (track.ended)
        stop_track(*copy);
    return copy;
}

// ApplyConstraints (§11.1.1): the device stays; how it is used changes.
Native apply_constraints(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    Realm::Internals& in = internals_of(interp);
    std::optional<MediaStreamTrackObject*> const found = this_as<MediaStreamTrackObject>(interp, this_value);
    if (!found)
        return std::nullopt;
    MediaStreamTrackObject& track = **found;
    std::optional<Constraints> constraints = read_constraints(in, js::argument(args, 0));
    if (!constraints)
        return std::nullopt;
    auto pending = new_pending(in);
    if (!pending)
        return std::nullopt;
    auto held = std::make_shared<js::Persistent>(interp.heap(), js::Value::object(&track));
    in.post_task([held, wait = pending->second, asked = std::move(*constraints)]() mutable {
        Realm::Internals& realm = wait->in();
        Realm::Internals::Entry const entry(realm);
        auto& mine = *static_cast<MediaStreamTrackObject*>(held->value().as_object());
        js::Interpreter::Roots const roots(realm.interpreter);
        // An ended track has nothing to constrain, and one with no device
        // behind it nothing to choose from.
        if (mine.ended)
            return wait->resolve(js::Value::undefined());
        if (std::optional<std::string_view> const text = too_long(asked))
            return wait->reject(realm.interpreter.root(overconstrained_error(realm, *text, "The constraints cannot be satisfied")));
        std::vector<Candidate> candidates = mine.candidates;
        if (candidates.empty())
            candidates.emplace_back();
        media::Selection selection = media::select_settings(candidates, asked, mine.video);
        if (!selection.candidate)
            return wait->reject(realm.interpreter.root(overconstrained_error(realm, selection.failed, "The constraints cannot be satisfied")));
        auto const apply = [held, wait](Constraints given, Settings settings) {
            auto& target = *static_cast<MediaStreamTrackObject*>(held->value().as_object());
            target.constraints = std::move(given);
            if (!target.candidates.empty())
                target.settings = std::move(settings);
            if (target.sound) {
                if (auto* const voice = dynamic_cast<media::VoiceMicrophone*>(target.sound->from.get()))
                    voice->set_options(voice_options(target.settings));
            }
            target.made = {};
            target.made_at = -1e12;
            wait->resolve(js::Value::undefined());
        };
        // A camera that runs smaller or slower than is wanted now starts
        // again as it should; one that gives enough is only cut down.
        if (mine.video && mine.device && mine.camera) {
            platform::CameraMode const wanted = mine.device->modes[candidates[*selection.candidate].mode];
            platform::CameraMode const has = mine.camera->mode();
            if (wanted.width > has.width || wanted.height > has.height || wanted.rate > has.rate) {
                realm.hooks.capture->open_camera(mine.device->id, wanted,
                    carried(realm, CameraAnswer([held, wait, apply, given = std::move(asked), settings = std::move(selection.settings)](std::shared_ptr<platform::Camera> camera, std::string error) {
                        if (!wait->wanted())
                            return;
                        Realm::Internals::Entry const inner(wait->in());
                        auto& target = *static_cast<MediaStreamTrackObject*>(held->value().as_object());
                        if (!camera && !target.ended)
                            return wait->reject("NotReadableError", error);
                        if (!target.ended)
                            target.camera = std::move(camera);
                        apply(given, settings);
                    })));
                return;
            }
        }
        apply(std::move(asked), std::move(selection.settings));
    });
    return pending->first;
}

void install_track(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* const proto = define_interface(in, "MediaStreamTrack", in.prototype("EventTarget"));
    auto const text = [&](std::string_view name, auto read) {
        define_getter(in, *proto, name, [read](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<MediaStreamTrackObject*> const track = this_as<MediaStreamTrackObject>(interp, this_value);
            return track ? std::optional(internals_of(interp).string(read(**track))) : std::nullopt;
        });
    };
    text("kind", [](MediaStreamTrackObject const& track) { return std::string(track.video ? "video" : "audio"); });
    text("id", [](MediaStreamTrackObject const& track) { return track.id; });
    text("label", [](MediaStreamTrackObject const& track) { return track.label; });
    define_getter(
        in, *proto, "enabled",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<MediaStreamTrackObject*> const track = this_as<MediaStreamTrackObject>(interp, this_value);
            return track ? std::optional(js::Value::boolean((*track)->enabled)) : std::nullopt;
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<MediaStreamTrackObject*> const track = this_as<MediaStreamTrackObject>(interp, this_value);
            if (!track)
                return std::nullopt;
            (*track)->enabled = js::Interpreter::to_boolean(js::argument(args, 0));
            if ((*track)->sound)
                (*track)->sound->enabled = (*track)->enabled;
            return js::Value::undefined();
        });
    define_getter(in, *proto, "muted", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaStreamTrackObject*> const track = this_as<MediaStreamTrackObject>(interp, this_value);
        return track ? std::optional(js::Value::boolean((*track)->muted)) : std::nullopt;
    });
    text("readyState", [](MediaStreamTrackObject const& track) { return std::string(track.ended ? "ended" : "live"); });
    static constexpr std::string_view events[] = { "mute", "unmute", "ended" };
    define_event_handlers(in, *proto, events);
    define_operation(interpreter, *proto, "clone", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaStreamTrackObject*> const track = this_as<MediaStreamTrackObject>(interp, this_value);
        return track ? std::optional(js::Value::object(clone_track(internals_of(interp), **track))) : std::nullopt;
    });
    define_operation(interpreter, *proto, "stop", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaStreamTrackObject*> const track = this_as<MediaStreamTrackObject>(interp, this_value);
        if (!track)
            return std::nullopt;
        stop_track(**track);
        return js::Value::undefined();
    });
    define_operation(interpreter, *proto, "getCapabilities", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaStreamTrackObject*> const track = this_as<MediaStreamTrackObject>(interp, this_value);
        return track ? std::optional(capabilities_value(internals_of(interp), (*track)->candidates, (*track)->video)) : std::nullopt;
    });
    define_operation(interpreter, *proto, "getConstraints", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaStreamTrackObject*> const track = this_as<MediaStreamTrackObject>(interp, this_value);
        return track ? std::optional(constraints_value(internals_of(interp), (*track)->constraints)) : std::nullopt;
    });
    define_operation(interpreter, *proto, "getSettings", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaStreamTrackObject*> const track = this_as<MediaStreamTrackObject>(interp, this_value);
        return track ? std::optional(settings_value(internals_of(interp), **track)) : std::nullopt;
    });
    define_promise_operation(interpreter, *proto, "applyConstraints", 0, apply_constraints);

    // Media Capture from DOM Elements §4: a canvas's track.
    js::Object* const canvas = define_interface(in, "CanvasCaptureMediaStreamTrack", proto);
    define_getter(in, *canvas, "canvas", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaStreamTrackObject*> const track = this_as<MediaStreamTrackObject>(interp, this_value);
        if (track && !(*track)->canvas)
            return interp.throw_type_error("Illegal invocation");
        return track ? std::optional(js::Value::object((*track)->canvas)) : std::nullopt;
    });
    define_operation(interpreter, *canvas, "requestFrame", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaStreamTrackObject*> const track = this_as<MediaStreamTrackObject>(interp, this_value);
        if (!track)
            return std::nullopt;
        if (!(*track)->canvas)
            return interp.throw_type_error("Illegal invocation");
        if ((*track)->request_frame)
            (*track)->request_frame();
        return js::Value::undefined();
    });
}

// --- Streams (§4.2) -----------------------------------------------------------------------------

void add_to_stream(MediaStreamObject& stream, MediaStreamTrackObject& track)
{
    if (std::find(stream.tracks.begin(), stream.tracks.end(), &track) != stream.tracks.end())
        return;
    stream.tracks.push_back(&track);
    track.streams.push_back(&stream);
}

js::Value tracks_value(js::Interpreter& interp, MediaStreamObject const& stream, std::optional<bool> video)
{
    std::vector<js::Value> values;
    for (MediaStreamTrackObject* const track : stream.tracks) {
        if (!video || track->video == *video)
            values.push_back(js::Value::object(track));
    }
    return list_of(interp, values);
}

Native construct_stream(js::Interpreter& interp, Args args, js::Object*)
{
    Realm::Internals& in = internals_of(interp);
    js::Interpreter::Roots const roots(interp);
    std::vector<MediaStreamTrackObject*> tracks;
    if (js::Value const given = js::argument(args, 0); !given.is_undefined()) {
        if (auto const* const stream = value_as<MediaStreamObject>(given)) {
            tracks = stream->tracks;
        } else {
            if (!given.is_object())
                return interp.throw_type_error("Failed to construct 'MediaStream': parameter 1 is not a MediaStream or a sequence.");
            std::optional<std::vector<js::Value>> const list = interp.iterable_to_list(given);
            if (!list)
                return std::nullopt;
            for (js::Value const& entry : *list)
                interp.root(entry);
            for (js::Value const& entry : *list) {
                auto* const track = value_as<MediaStreamTrackObject>(entry);
                if (!track)
                    return interp.throw_type_error("Failed to construct 'MediaStream': Failed to convert value to 'MediaStreamTrack'.");
                tracks.push_back(track);
            }
        }
    }
    return js::Value::object(new_media_stream(in, std::move(tracks)));
}

void install_stream(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* const proto = define_interface(in, "MediaStream", in.prototype("EventTarget"), construct_stream);
    define_getter(in, *proto, "id", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaStreamObject*> const stream = this_as<MediaStreamObject>(interp, this_value);
        return stream ? std::optional(internals_of(interp).string((*stream)->id)) : std::nullopt;
    });
    for (auto const& [name, video] : { std::pair<char const*, std::optional<bool>> { "getAudioTracks", false }, { "getVideoTracks", true }, { "getTracks", std::nullopt } }) {
        define_operation(interpreter, *proto, name, 0, [which = video](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<MediaStreamObject*> const stream = this_as<MediaStreamObject>(interp, this_value);
            return stream ? std::optional(tracks_value(interp, **stream, which)) : std::nullopt;
        });
    }
    define_operation(interpreter, *proto, "getTrackById", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<MediaStreamObject*> const stream = this_as<MediaStreamObject>(interp, this_value);
        std::optional<std::string> const id = stream ? internals_of(interp).to_utf8(js::argument(args, 0)) : std::nullopt;
        if (!id)
            return std::nullopt;
        for (MediaStreamTrackObject* const track : (*stream)->tracks) {
            if (track->id == *id)
                return js::Value::object(track);
        }
        return js::Value::null();
    });
    define_operation(interpreter, *proto, "addTrack", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<MediaStreamObject*> const stream = this_as<MediaStreamObject>(interp, this_value);
        if (!stream)
            return std::nullopt;
        auto* const track = value_as<MediaStreamTrackObject>(js::argument(args, 0));
        if (!track)
            return interp.throw_type_error("Failed to execute 'addTrack' on 'MediaStream': parameter 1 is not of type 'MediaStreamTrack'.");
        add_to_stream(**stream, *track);
        tell_players(**stream);
        return js::Value::undefined();
    });
    define_operation(interpreter, *proto, "removeTrack", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<MediaStreamObject*> const stream = this_as<MediaStreamObject>(interp, this_value);
        if (!stream)
            return std::nullopt;
        auto* const track = value_as<MediaStreamTrackObject>(js::argument(args, 0));
        if (!track)
            return interp.throw_type_error("Failed to execute 'removeTrack' on 'MediaStream': parameter 1 is not of type 'MediaStreamTrack'.");
        if (std::erase((*stream)->tracks, track) != 0) {
            std::erase(track->streams, *stream);
            tell_players(**stream);
        }
        return js::Value::undefined();
    });
    define_operation(interpreter, *proto, "clone", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaStreamObject*> const stream = this_as<MediaStreamObject>(interp, this_value);
        if (!stream)
            return std::nullopt;
        js::Interpreter::Roots const roots(interp);
        std::vector<MediaStreamTrackObject*> tracks;
        for (MediaStreamTrackObject* const track : (*stream)->tracks) {
            tracks.push_back(clone_track(internals_of(interp), *track));
            interp.root(js::Value::object(tracks.back()));
        }
        return js::Value::object(new_media_stream(internals_of(interp), std::move(tracks)));
    });
    define_getter(in, *proto, "active", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaStreamObject*> const stream = this_as<MediaStreamObject>(interp, this_value);
        return stream ? std::optional(js::Value::boolean((*stream)->active())) : std::nullopt;
    });
    static constexpr std::string_view events[] = { "addtrack", "removetrack" };
    define_event_handlers(in, *proto, events);
}

// --- Events and errors --------------------------------------------------------------------------

// The members every event's dictionary has; false when reading one threw.
bool read_event_init(js::Interpreter& interp, js::Value const& init, bool (&flags)[3])
{
    static constexpr std::string_view names[] = { "bubbles", "cancelable", "composed" };
    for (std::size_t i = 0; i < 3 && init.is_object(); ++i) {
        std::optional<js::Value> const value = interp.get(init, names[i]);
        if (!value)
            return false;
        flags[i] = js::Interpreter::to_boolean(*value);
    }
    return true;
}

js::Value event_member(js::Value const& event, std::size_t index)
{
    auto const* const object = value_as<EventObject>(event);
    return object && index < object->members.size() ? object->members[index] : js::Value::undefined();
}

void install_stream_events(Realm::Internals& in)
{
    js::Object* const track_event = define_interface(
        in, "MediaStreamTrackEvent", in.prototype("Event"),
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            if (args.size() < 2)
                return interp.throw_type_error("Failed to construct 'MediaStreamTrackEvent': 2 arguments required.");
            std::optional<std::string> const type = internals.to_utf8(args[0]);
            if (!type)
                return std::nullopt;
            js::Value const init = args[1];
            if (!init.is_nullish() && !init.is_object())
                return interp.throw_type_error("Failed to construct 'MediaStreamTrackEvent': parameter 2 is not of type 'MediaStreamTrackEventInit'.");
            js::Interpreter::Roots const roots(interp);
            bool flags[3] = {};
            if (!read_event_init(interp, init, flags))
                return std::nullopt;
            std::optional<js::Value> const track = init.is_object() ? interp.get(init, "track") : std::optional(js::Value::undefined());
            if (!track)
                return std::nullopt;
            if (!value_as<MediaStreamTrackObject>(*track))
                return interp.throw_type_error("Failed to construct 'MediaStreamTrackEvent': member track is not of type 'MediaStreamTrack'.");
            interp.root(*track);
            EventObject* const event = internals.new_event("MediaStreamTrackEvent", *type, flags[0], flags[1]);
            event->composed = flags[2];
            event->members = { *track };
            return js::Value::object(event);
        },
        2);
    define_getter(in, *track_event, "track", [](js::Interpreter&, js::Value const& this_value, Args) -> Native { return event_member(this_value, 0); });

    js::Object* const change = define_interface(
        in, "DeviceChangeEvent", in.prototype("Event"),
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            if (args.empty())
                return interp.throw_type_error("Failed to construct 'DeviceChangeEvent': 1 argument required.");
            std::optional<std::string> const type = internals.to_utf8(args[0]);
            if (!type)
                return std::nullopt;
            js::Value const init = js::argument(args, 1);
            if (!init.is_nullish() && !init.is_object())
                return interp.throw_type_error("Failed to construct 'DeviceChangeEvent': parameter 2 is not of type 'DeviceChangeEventInit'.");
            js::Interpreter::Roots const roots(interp);
            bool flags[3] = {};
            if (!read_event_init(interp, init, flags))
                return std::nullopt;
            std::optional<js::Value> const devices = init.is_object() ? interp.get(init, "devices") : std::optional(js::Value::undefined());
            if (!devices)
                return std::nullopt;
            std::vector<js::Value> list;
            if (!devices->is_undefined()) {
                interp.root(*devices);
                if (!devices->is_object())
                    return interp.throw_type_error("Failed to construct 'DeviceChangeEvent': member devices is not a sequence.");
                std::optional<std::vector<js::Value>> const given = interp.iterable_to_list(*devices);
                if (!given)
                    return std::nullopt;
                for (js::Value const& device : *given) {
                    if (!value_as<MediaDeviceInfoObject>(device))
                        return interp.throw_type_error("Failed to construct 'DeviceChangeEvent': Failed to convert value to 'MediaDeviceInfo'.");
                    list.push_back(interp.root(device));
                }
            }
            js::Value const all = interp.root(list_of(interp, list));
            js::Value const inserted = interp.root(list_of(interp, {}));
            for (js::Value const& each : { all, inserted })
                static_cast<void>(js::set_integrity_level(interp, *each.as_object(), true));
            EventObject* const event = internals.new_event("DeviceChangeEvent", *type, flags[0], flags[1]);
            event->composed = flags[2];
            event->members = { all, inserted };
            return js::Value::object(event);
        },
        1);
    define_getter(in, *change, "devices", [](js::Interpreter&, js::Value const& this_value, Args) -> Native { return event_member(this_value, 0); });
    define_getter(in, *change, "userInsertedDevices", [](js::Interpreter&, js::Value const& this_value, Args) -> Native { return event_member(this_value, 1); });

    js::Object* const error = define_interface(
        in, "OverconstrainedError", in.prototype("DOMException"),
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            if (args.empty())
                return interp.throw_type_error("Failed to construct 'OverconstrainedError': 1 argument required.");
            std::optional<std::string> const constraint = internals.to_utf8(args[0]);
            if (!constraint)
                return std::nullopt;
            std::optional<std::string> const message = args.size() > 1 && !args[1].is_undefined() ? internals.to_utf8(args[1]) : std::optional(std::string());
            if (!message)
                return std::nullopt;
            return overconstrained_error(internals, *constraint, *message);
        },
        1);
    define_getter(in, *error, "constraint", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<js::Value> const constraint = this_value.is_object() ? interp.get(this_value, "__constraint") : std::optional(js::Value::undefined());
        if (constraint && constraint->is_undefined())
            return interp.throw_type_error("Illegal invocation");
        return constraint;
    });
}

// --- Permissions (https://w3c.github.io/permissions/) -------------------------------------------

class PermissionStatusObject final : public EventTargetObject {
public:
    PermissionStatusObject(js::Object* prototype, Realm::Internals& realm)
        : EventTargetObject(prototype)
        , in(realm)
        , alive(realm.alive)
    {
        in.permission_statuses.push_back(this);
    }
    ~PermissionStatusObject() override
    {
        if (!alive.expired())
            std::erase(in.permission_statuses, static_cast<js::Object*>(this));
    }
    Realm::Internals& in;
    std::weak_ptr<bool> alive;
    std::string name;
    std::string state;
};

// The names the registry and the shipping engines know. Notifications, the
// camera and the microphone answer what the reader has said of the site
// ("prompt" until asked); every other one is denied, since nothing here asks
// the reader for it and nothing here has the device.
std::string permission_state(Realm::Internals& in, std::string_view name)
{
    if (name == "notifications") {
        std::string const state = notification_permission(in);
        return state == "default" ? "prompt" : state;
    }
    if (name == "camera" || name == "microphone") {
        Permission const permission = permission_for(in, name);
        return permission == Permission::Granted ? "granted" : permission == Permission::Prompt ? "prompt" : "denied";
    }
    return "denied";
}

bool kept_by_listeners(EventTargetObject const& target) { return !target.listeners.empty() || !target.handlers.empty(); }

}

void install_permissions(Realm::Internals& in, js::Object& navigator)
{
    js::Object* const status = define_interface(in, "PermissionStatus", in.prototype("EventTarget"));
    static constexpr std::string_view status_events[] = { "change" };
    define_event_handlers(in, *status, status_events);
    define_getter(in, *status, "state", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<PermissionStatusObject*> const found = this_as<PermissionStatusObject>(interp, this_value);
        return found ? std::optional(internals_of(interp).string((*found)->state)) : std::nullopt;
    });
    define_getter(in, *status, "name", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<PermissionStatusObject*> const found = this_as<PermissionStatusObject>(interp, this_value);
        return found ? std::optional(internals_of(interp).string((*found)->name)) : std::nullopt;
    });
    js::Object* const permissions = define_interface(in, "Permissions", nullptr);
    define_promise_operation(in.interpreter, *permissions, "query", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        js::Value const descriptor = js::argument(args, 0);
        if (!descriptor.is_object())
            return interp.throw_type_error("Failed to execute 'query' on 'Permissions': parameter 1 is not of type 'PermissionDescriptor'.");
        std::optional<js::Value> const name_value = interp.get(descriptor, "name");
        if (!name_value)
            return std::nullopt;
        if (name_value->is_undefined())
            return interp.throw_type_error("Failed to execute 'query' on 'Permissions': Failed to read the 'name' property from 'PermissionDescriptor': Required member is undefined.");
        std::optional<std::string> const name = internals.to_utf8(*name_value);
        if (!name)
            return std::nullopt;
        static constexpr std::string_view names[] = { "accelerometer", "ambient-light-sensor", "background-fetch", "background-sync", "bluetooth",
            "camera", "clipboard-read", "clipboard-write", "display-capture", "geolocation", "gyroscope", "idle-detection", "local-fonts",
            "magnetometer", "microphone", "midi", "nfc", "notifications", "payment-handler", "persistent-storage", "push", "screen-wake-lock",
            "storage-access", "top-level-storage-access", "window-management", "xr-spatial-tracking" };
        if (std::find(std::begin(names), std::end(names), *name) == std::end(names))
            return interp.throw_type_error("Failed to execute 'query' on 'Permissions': Failed to read the 'name' property from 'PermissionDescriptor': The provided value '" + *name + "' is not a valid enum value of type PermissionName.");
        auto* const made = interp.heap().allocate<PermissionStatusObject>(internals.prototype("PermissionStatus"), internals);
        made->name = *name;
        made->state = permission_state(internals, *name);
        js::Interpreter::Roots const roots(interp);
        interp.root(js::Value::object(made));
        return resolved_promise(interp, js::Value::object(made));
    });
    define_getter(in, navigator, "permissions", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        return js::Value::object(same_object(internals, "navigator.permissions", [&] {
            return interp.heap().allocate<PlainPlatformObject>(internals.prototype("Permissions"), internals.realm_record);
        }));
    });
}

void install_media_devices(Realm::Internals& in, js::Object& navigator)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* const info = define_interface(in, "MediaDeviceInfo", nullptr);
    struct Member {
        char const* name;
        std::string MediaDeviceInfoObject::* text;
    };
    static constexpr Member members[] = { { "deviceId", &MediaDeviceInfoObject::device_id }, { "kind", &MediaDeviceInfoObject::kind },
        { "label", &MediaDeviceInfoObject::label }, { "groupId", &MediaDeviceInfoObject::group_id } };
    for (Member const& member : members) {
        define_getter(in, *info, member.name, [text = member.text](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<MediaDeviceInfoObject*> const found = this_as<MediaDeviceInfoObject>(interp, this_value);
            return found ? std::optional(internals_of(interp).string((*found)->*text)) : std::nullopt;
        });
    }
    define_operation(interpreter, *info, "toJSON", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaDeviceInfoObject*> const found = this_as<MediaDeviceInfoObject>(interp, this_value);
        if (!found)
            return std::nullopt;
        js::Interpreter::Roots const roots(interp);
        js::Object* const json = interp.new_object();
        interp.root(js::Value::object(json));
        for (Member const& member : members)
            set_member(internals_of(interp), *json, member.name, internals_of(interp).string((*found)->*member.text));
        return js::Value::object(json);
    });
    js::Object* const input = define_interface(in, "InputDeviceInfo", info);
    define_operation(interpreter, *input, "getCapabilities", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaDeviceInfoObject*> const found = this_as<MediaDeviceInfoObject>(interp, this_value);
        return found ? std::optional(capabilities_value(internals_of(interp), (*found)->candidates, (*found)->kind == "videoinput")) : std::nullopt;
    });

    js::Object* const devices = define_interface(in, "MediaDevices", in.prototype("EventTarget"));
    static constexpr std::string_view device_events[] = { "devicechange" };
    define_event_handlers(in, *devices, device_events);
    define_promise_operation(interpreter, *devices, "enumerateDevices", 0, enumerate_devices);
    define_operation(interpreter, *devices, "getSupportedConstraints", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        js::Interpreter::Roots const roots(interp);
        js::Object* const supported = interp.new_object();
        interp.root(js::Value::object(supported));
        for (PropertyInfo const& property : media::properties())
            set_member(internals_of(interp), *supported, property.name, js::Value::boolean(true));
        return js::Value::object(supported);
    });
    define_promise_operation(interpreter, *devices, "getUserMedia", 0, get_user_media);
    define_promise_operation(interpreter, *devices, "getDisplayMedia", 0, get_display_media);
    define_getter(in, navigator, "mediaDevices", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        return js::Value::object(same_object(internals, "navigator.mediaDevices", [&] {
            return interp.heap().allocate<EventTargetObject>(internals.prototype("MediaDevices"));
        }));
    });
}

void install_media_streams(Realm::Internals& in)
{
    install_track(in);
    install_stream(in);
    install_stream_events(in);
}

// --- The objects --------------------------------------------------------------------------------

MediaStreamTrackObject::MediaStreamTrackObject(js::Object* prototype, Realm::Internals& realm)
    : EventTargetObject(prototype)
    , in(realm)
    , alive(realm.alive)
{
    in.media_tracks.push_back(this);
}

MediaStreamTrackObject::~MediaStreamTrackObject()
{
    if (sound)
        sound->live = false;
    if (ended || alive.expired())
        return;
    std::erase(in.media_tracks, static_cast<js::Object*>(this));
    // The host is told once the collection is over.
    if (device && !in.unloading)
        in.post_task([realm = &in] { report_use(*realm); });
}

void MediaStreamTrackObject::trace(js::Tracer& tracer)
{
    EventTargetObject::trace(tracer);
    tracer.visit(canvas);
    for (MediaStreamObject* const stream : streams)
        tracer.visit(static_cast<js::Object*>(stream));
}

void MediaStreamObject::trace(js::Tracer& tracer)
{
    EventTargetObject::trace(tracer);
    for (MediaStreamTrackObject* const track : tracks)
        tracer.visit(static_cast<js::Object*>(track));
    for (js::Object* const player : players)
        tracer.visit(player);
}

bool MediaStreamObject::active() const
{
    return std::any_of(tracks.begin(), tracks.end(), [](MediaStreamTrackObject const* track) { return !track->ended; });
}

MediaStreamObject* new_media_stream(Realm::Internals& in, std::vector<MediaStreamTrackObject*> tracks)
{
    js::Interpreter::Roots const roots(in.interpreter);
    for (MediaStreamTrackObject* const track : tracks)
        in.interpreter.root(js::Value::object(track));
    auto* const stream = in.interpreter.heap().allocate<MediaStreamObject>(in.prototype("MediaStream"));
    stream->id = random_uuid();
    for (MediaStreamTrackObject* const track : tracks)
        add_to_stream(*stream, *track);
    return stream;
}

MediaStreamTrackObject* new_media_track(Realm::Internals& in, bool video, std::string label, std::string_view interface)
{
    auto* const track = in.interpreter.heap().allocate<MediaStreamTrackObject>(in.prototype(interface), in);
    track->video = video;
    track->id = random_uuid();
    track->label = std::move(label);
    return track;
}

bool transferable_media_track(js::Object const& object)
{
    auto const* const track = dynamic_cast<MediaStreamTrackObject const*>(&object);
    return track && !track->canvas;
}

std::shared_ptr<MediaTrackCopy const> take_media_track(js::Object& object)
{
    auto& track = static_cast<MediaStreamTrackObject&>(object);
    if (track.ended)
        return nullptr;
    auto copy = std::make_shared<MediaTrackCopy>();
    copy->video = track.video;
    copy->id = track.id;
    copy->label = track.label;
    copy->enabled = track.enabled;
    copy->muted = track.muted;
    copy->camera = track.camera;
    copy->microphone = track.sound ? track.sound->from : nullptr;
    copy->device = track.device;
    copy->candidates = track.candidates;
    copy->constraints = track.constraints;
    copy->settings = track.settings;
    stop_track(track);
    return copy;
}

std::optional<js::Value> media_track_from_copy(Realm::Internals& in, MediaTrackCopy const& copy)
{
    if (in.worker != nullptr)
        return std::nullopt;
    MediaStreamTrackObject* const track = new_media_track(in, copy.video, copy.label);
    track->id = copy.id;
    track->enabled = copy.enabled;
    track->muted = copy.muted;
    track->camera = copy.camera;
    if (copy.microphone) {
        track->sound = std::make_shared<TrackSound>();
        track->sound->from = copy.microphone;
        track->sound->enabled = copy.enabled;
    }
    track->device = copy.device;
    track->candidates = copy.candidates;
    track->constraints = copy.constraints;
    track->settings = copy.settings;
    report_use(in);
    return js::Value::object(track);
}

void end_media_track(MediaStreamTrackObject& track)
{
    if (track.ended)
        return;
    stop_track(track);
    if (track.alive.expired() || track.in.unloading)
        return;
    auto held = std::make_shared<js::Persistent>(track.in.interpreter.heap(), js::Value::object(&track));
    track.in.post_task([held, &in = track.in] {
        Realm::Internals::Entry const entry(in);
        fire(in, held->value().as_object(), "ended");
    });
}

namespace {

// The middle of a picture in the shape asked for, scaled down to it: each
// pixel the average of those it covers.
std::shared_ptr<Bitmap const> cut_and_scaled(Bitmap const& from, int width, int height)
{
    // The part used: as wide or as tall as the picture, in the new shape.
    std::int64_t used_width = from.width();
    std::int64_t used_height = from.height();
    if (used_width * height > used_height * width)
        used_width = std::max<std::int64_t>(1, used_height * width / height);
    else
        used_height = std::max<std::int64_t>(1, used_width * height / width);
    std::int64_t const left = (from.width() - used_width) / 2;
    std::int64_t const top = (from.height() - used_height) / 2;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    std::uint8_t const* const source = from.pixels().data();
    std::size_t at = 0;
    for (std::int64_t y = 0; y < height; ++y) {
        std::int64_t const y0 = top + y * used_height / height;
        std::int64_t const y1 = std::max(y0 + 1, top + (y + 1) * used_height / height);
        for (std::int64_t x = 0; x < width; ++x) {
            std::int64_t const x0 = left + x * used_width / width;
            std::int64_t const x1 = std::max(x0 + 1, left + (x + 1) * used_width / width);
            std::uint32_t sum[4] = {};
            for (std::int64_t sy = y0; sy < y1; ++sy) {
                std::uint8_t const* pixel = source + (sy * from.width() + x0) * 4;
                for (std::int64_t sx = x0; sx < x1; ++sx, pixel += 4) {
                    for (int c = 0; c < 4; ++c)
                        sum[c] += pixel[c];
                }
            }
            auto const count = static_cast<std::uint32_t>((y1 - y0) * (x1 - x0));
            for (int c = 0; c < 4; ++c)
                pixels[at++] = static_cast<std::uint8_t>((sum[c] + count / 2) / count);
        }
    }
    return std::make_shared<Bitmap>(width, height, std::move(pixels));
}

}

platform::Camera::Frame track_picture(MediaStreamTrackObject& track)
{
    if (!track.video || !track.camera)
        return track.made;
    platform::Camera::Frame const latest = track.camera->latest();
    if (!latest.picture || (latest.serial == track.made_from && track.enabled == track.made_enabled && track.made.picture))
        return track.made;
    // Fewer pictures a second than the camera gives: those too soon after
    // the last are passed over.
    double const now = track.in.now();
    double const rate = track.settings.number(Property::FrameRate);
    if (track.made.picture && track.enabled == track.made_enabled && rate > 0 && rate < track.camera->mode().rate * 0.99 && now - track.made_at < 1000 / rate * 0.95)
        return track.made;
    int width = latest.picture->width();
    int height = latest.picture->height();
    if (track.device) {
        width = std::max(1, static_cast<int>(track.settings.number(Property::Width, width)));
        height = std::max(1, static_cast<int>(track.settings.number(Property::Height, height)));
    }
    track.made_from = latest.serial;
    track.made_enabled = track.enabled;
    track.made_at = now;
    if (!track.enabled) {
        if (!track.made.picture || track.made.picture->width() != width || track.made.picture->height() != height || track.made.picture == latest.picture)
            track.made.picture = std::make_shared<Bitmap>(width, height, Color::rgb(0, 0, 0));
        else if (std::vector<std::uint8_t> const& pixels = track.made.picture->pixels(); pixels.size() >= 3 && (pixels[0] | pixels[1] | pixels[2]) != 0)
            track.made.picture = std::make_shared<Bitmap>(width, height, Color::rgb(0, 0, 0));
    } else if (width == latest.picture->width() && height == latest.picture->height()) {
        track.made.picture = latest.picture;
    } else {
        track.made.picture = cut_and_scaled(*latest.picture, width, height);
    }
    ++track.made.serial;
    return track.made;
}

// --- Listening to a track -----------------------------------------------------------------------

TrackListener::TrackListener(std::shared_ptr<TrackSound> sound, unsigned rate, unsigned channels)
    : m_sound(std::move(sound))
    , m_from(m_sound->from)
    , m_rate(rate)
    , m_channels(channels)
    , m_at(m_from->recorded())
{
    if (m_from->rate() != rate)
        m_resampler = std::make_unique<media::Resampler>(static_cast<int>(channels), static_cast<int>(m_from->rate()), static_cast<int>(rate));
}

void TrackListener::from_now()
{
    m_at = m_from->recorded();
    m_waiting.clear();
}

std::size_t TrackListener::ready()
{
    unsigned const have = m_from->channels();
    std::vector<float>& taken = m_taken;
    for (;;) {
        taken.resize(std::size_t { 1024 } * have);
        std::size_t const frames = m_from->read(m_at, taken);
        if (frames == 0)
            break;
        // To the listener's channels: one is every one's, and more than the
        // listener has are mixed into those there are.
        m_mixed.assign(frames * m_channels, 0.0F);
        if (m_sound->enabled && m_sound->live) {
            for (std::size_t i = 0; i < frames; ++i) {
                if (have == 1) {
                    for (unsigned c = 0; c < m_channels; ++c)
                        m_mixed[i * m_channels + c] = taken[i];
                } else if (m_channels == 1) {
                    float sum = 0;
                    for (unsigned c = 0; c < have; ++c)
                        sum += taken[i * have + c];
                    m_mixed[i] = sum / static_cast<float>(have);
                } else {
                    for (unsigned c = 0; c < std::min(have, m_channels); ++c)
                        m_mixed[i * m_channels + c] = taken[i * have + c];
                }
            }
        }
        if (m_resampler)
            m_resampler->resample(m_mixed, m_waiting);
        else
            m_waiting.insert(m_waiting.end(), m_mixed.begin(), m_mixed.end());
    }
    // What was left too long is let go: this is heard as it happens.
    std::size_t const most = static_cast<std::size_t>(m_rate) / 5 * m_channels;
    if (m_waiting.size() > most)
        m_waiting.erase(m_waiting.begin(), m_waiting.end() - static_cast<std::ptrdiff_t>(most / 2));
    return m_waiting.size() / m_channels;
}

void TrackListener::add_to(std::span<float> interleaved)
{
    std::size_t const samples = std::min(interleaved.size(), m_waiting.size());
    for (std::size_t i = 0; i < samples; ++i)
        interleaved[i] += m_waiting[i];
    m_waiting.erase(m_waiting.begin(), m_waiting.begin() + static_cast<std::ptrdiff_t>(samples));
}

// --- What the realm does with them --------------------------------------------------------------

void trace_media_streams(Realm::Internals& in, js::Tracer& tracer)
{
    for (js::Object* const object : in.media_tracks) {
        if (kept_by_listeners(*static_cast<MediaStreamTrackObject*>(object)))
            tracer.visit(object);
    }
    for (js::Object* const object : in.permission_statuses) {
        if (kept_by_listeners(*static_cast<PermissionStatusObject*>(object)))
            tracer.visit(object);
    }
}

void media_streams_seen(Realm::Internals& in)
{
    if (in.waiting_to_be_seen.empty())
        return;
    Realm::Internals::Entry const entry(in);
    for (std::function<void()> const& then : std::exchange(in.waiting_to_be_seen, {}))
        then();
}

void end_media_streams(Realm::Internals& in)
{
    in.waiting_to_be_seen.clear();
    // (Each takes itself out of the list, and nothing is said to a page
    // that is going.)
    while (!in.media_tracks.empty()) {
        auto& track = *static_cast<MediaStreamTrackObject*>(in.media_tracks.back());
        track.ended = true;
        if (track.sound)
            track.sound->live = false;
        track.sound.reset();
        track.camera.reset();
        track.request_frame = nullptr;
        in.media_tracks.pop_back();
    }
    report_use(in);
}

void Realm::permissions_changed()
{
    std::vector<Internals*> realms;
    each_realm_under(*m_internals, realms);
    for (Internals* const each : realms) {
        Internals& in = *each;
        Internals::Entry const entry(in);
        js::Interpreter::Roots const roots(in.interpreter);
        std::vector<js::Object*> const statuses = in.permission_statuses;
        for (js::Object* const object : statuses)
            in.interpreter.root(js::Value::object(object));
        for (js::Object* const object : statuses) {
            auto& status = *static_cast<PermissionStatusObject*>(object);
            std::string state = permission_state(in, status.name);
            if (state == status.state)
                continue;
            status.state = std::move(state);
            fire(in, &status, "change");
        }
        // What the reader has taken back stops at once.
        std::vector<js::Object*> const tracks = in.media_tracks;
        for (js::Object* const object : tracks)
            in.interpreter.root(js::Value::object(object));
        for (js::Object* const object : tracks) {
            auto& track = *static_cast<MediaStreamTrackObject*>(object);
            if (track.device && track.device->kind != CaptureDevice::Kind::Display && permission_for(in, track.device->kind) == Permission::Denied)
                end_media_track(track);
        }
    }
}

void Realm::stop_capture()
{
    std::vector<Internals*> realms;
    each_realm_under(*m_internals, realms);
    for (Internals* const each : realms) {
        Internals::Entry const entry(*each);
        js::Interpreter::Roots const roots(each->interpreter);
        std::vector<js::Object*> const tracks = each->media_tracks;
        for (js::Object* const object : tracks)
            each->interpreter.root(js::Value::object(object));
        for (js::Object* const object : tracks) {
            if (auto& track = *static_cast<MediaStreamTrackObject*>(object); track.device)
                end_media_track(track);
        }
    }
}

void Realm::capture_devices_changed()
{
    std::vector<Internals*> realms;
    each_realm_under(*m_internals, realms);
    for (Internals* const each : realms) {
        Internals& in = *each;
        {
            Internals::Entry const entry(in);
            js::Interpreter::Roots const roots(in.interpreter);
            std::vector<js::Object*> const tracks = in.media_tracks;
            for (js::Object* const object : tracks)
                in.interpreter.root(js::Value::object(object));
            for (js::Object* const object : tracks) {
                auto& track = *static_cast<MediaStreamTrackObject*>(object);
                if ((track.camera && !track.camera->ok()) || (track.sound && !track.sound->from->ok()))
                    end_media_track(track);
            }
        }
        // devicechange (§9.2.4): when the page is seen, and only when what
        // it could enumerate is not what it was.
        if (!in.hooks.capture || !in.same_objects.contains("navigator.mediaDevices"))
            continue;
        std::weak_ptr<bool> const alive = in.alive;
        when_seen(in, [&in, alive] {
            in.hooks.capture->list(carried(in, ListAnswer([&in, alive](std::vector<CaptureDevice> devices) {
                if (alive.expired() || in.unloading || in.discarded)
                    return;
                std::string now = devices_told_apart(devices);
                if (now == in.capture_devices_seen)
                    return;
                in.capture_devices_seen = std::move(now);
                Internals::Entry const entry(in);
                js::Interpreter::Roots const roots(in.interpreter);
                js::Value const all = in.interpreter.root(device_infos(in, std::move(devices)));
                js::Value const inserted = in.interpreter.root(list_of(in.interpreter, {}));
                for (js::Value const& list : { all, inserted })
                    static_cast<void>(js::set_integrity_level(in.interpreter, *list.as_object(), true));
                EventObject* const event = in.new_event("DeviceChangeEvent", "devicechange", false, false);
                in.interpreter.root(js::Value::object(event));
                event->is_trusted = true;
                event->members = { all, inserted };
                in.dispatch(*event, in.same_objects.at("navigator.mediaDevices"));
            })));
        });
    }
}

}
