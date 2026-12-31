#include "bindings/NodeSupport.h"

// The window: the global object's Web API — timers and animation frames,
// location, history, navigator, screen, the storages, matchMedia, URL and
// URLSearchParams, DOMException, the observers a page constructs and the
// small things (atob, alert, performance) scripts reach for on every page.

#include "core/Ascii.h"
#include "core/Base64.h"
#include "core/Unicode.h"
#include "crypto/Sha2.h"
#include "css/Stylesheets.h"
#include "net/Http.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::bindings {

// --- StorageObject ------------------------------------------------------------------

std::mutex& storage_areas_mutex()
{
    static std::mutex mutex;
    return mutex;
}

std::optional<std::string> StorageObject::find(std::string_view key) const
{
    std::lock_guard<std::mutex> const lock(storage_areas_mutex());
    for (auto const& [name, value] : area().items) {
        if (name == key)
            return value;
    }
    return std::nullopt;
}

std::size_t StorageObject::length() const
{
    std::lock_guard<std::mutex> const lock(storage_areas_mutex());
    return area().items.size();
}

std::optional<std::string> StorageObject::key_at(std::size_t index) const
{
    std::lock_guard<std::mutex> const lock(storage_areas_mutex());
    std::vector<std::pair<std::string, std::string>> const& items = area().items;
    return index < items.size() ? std::optional<std::string>(items[index].first) : std::nullopt;
}

void StorageObject::put_item(std::string key, std::string value)
{
    std::lock_guard<std::mutex> const lock(storage_areas_mutex());
    StorageArea& storage = area();
    ++storage.changes;
    for (auto& [name, existing] : storage.items) {
        if (name == key) {
            existing = std::move(value);
            return;
        }
    }
    storage.items.emplace_back(std::move(key), std::move(value));
}

bool StorageObject::remove_item(std::string_view key)
{
    std::lock_guard<std::mutex> const lock(storage_areas_mutex());
    StorageArea& storage = area();
    auto const it = std::find_if(storage.items.begin(), storage.items.end(), [key](auto const& item) { return item.first == key; });
    if (it == storage.items.end())
        return false;
    storage.items.erase(it);
    ++storage.changes;
    return true;
}

void StorageObject::clear_items()
{
    std::lock_guard<std::mutex> const lock(storage_areas_mutex());
    StorageArea& storage = area();
    if (storage.items.empty())
        return;
    storage.items.clear();
    ++storage.changes;
}

std::optional<js::PropertyDescriptor> StorageObject::get_own_property(js::PropertyKey const& key) const
{
    if (key.is_string()) {
        js::Heap::NoCollect const guard(*heap()); // a fresh string the caller has not rooted yet
        std::string const name = key.is_index() ? std::to_string(key.as_index()) : key.as_atom()->to_utf8();
        if (std::optional<std::string> const value = find(name))
            return js::PropertyDescriptor::data(js::Value::string(heap()->string(*value)), js::default_attributes);
    }
    return Object::get_own_property(key);
}

std::optional<js::Value> StorageObject::get(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& receiver)
{
    if (key.is_string() && !has_property(key)) {
        std::string const name = key.is_index() ? std::to_string(key.as_index()) : key.as_atom()->to_utf8();
        if (std::optional<std::string> const value = find(name))
            return js::Value::string(interpreter.string(*value));
    }
    return Object::get(interpreter, key, receiver);
}

std::optional<bool> StorageObject::set(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& value, js::Value const& receiver)
{
    if (!key.is_string() || has_property(key))
        return Object::set(interpreter, key, value, receiver);
    std::optional<js::JsString*> const text = interpreter.to_string(value);
    if (!text)
        return std::nullopt;
    put_item(key.is_index() ? std::to_string(key.as_index()) : key.as_atom()->to_utf8(), (*text)->to_utf8());
    return true;
}

bool StorageObject::delete_property(js::PropertyKey const& key)
{
    if (key.is_string()) {
        std::string const name = key.is_index() ? std::to_string(key.as_index()) : key.as_atom()->to_utf8();
        if (remove_item(name))
            return true;
    }
    return Object::delete_property(key);
}

std::vector<js::PropertyKey> StorageObject::own_keys() const
{
    std::vector<js::PropertyKey> keys;
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> const lock(storage_areas_mutex());
        for (auto const& [name, value] : area().items)
            names.push_back(name);
    }
    for (std::string const& name : names)
        keys.push_back(heap()->key(name));
    for (js::PropertyKey const& key : Object::own_keys())
        keys.push_back(key);
    return keys;
}

namespace {

// --- Timers ------------------------------------------------------------------------------

int schedule_timer(Realm::Internals& in, js::Value const& callback, double delay, std::vector<js::Value> const& arguments,
    double interval, bool animation_frame)
{
    Timer timer;
    timer.id = in.agent.next_timer_id++;
    timer.due = in.now() + std::max(0.0, std::isfinite(delay) ? delay : 0.0);
    timer.sequence = in.agent.next_sequence++;
    timer.owner = &in;
    timer.interval = interval;
    timer.animation_frame = animation_frame;
    timer.callback = std::make_unique<js::Persistent>(in.interpreter.heap(), callback);
    for (js::Value const& argument : arguments)
        timer.arguments.push_back(std::make_unique<js::Persistent>(in.interpreter.heap(), argument));
    int const id = timer.id;
    in.trace((animation_frame ? "animation frame " : interval >= 0 ? "interval " : "timer ") + std::to_string(id) + " set for "
        + std::to_string(static_cast<long>(timer.due)) + " ms");
    in.agent.timers.push_back(std::move(timer));
    return id;
}

Native set_timer(js::Interpreter& interpreter, Args args, bool repeat)
{
    Realm::Internals& in = internals_of(interpreter);
    js::Value handler = js::argument(args, 0);
    if (!js::Interpreter::is_callable(handler)) {
        // A string of source, or anything else made one (§8.6 step 8).
        std::optional<js::JsString*> const text = interpreter.to_string(handler);
        if (!text)
            return std::nullopt;
        handler = js::Value::string(*text);
        // §8.6 step 9.3: a string the page's policy will not let compile
        // schedules nothing (EnsureCSPDoesNotBlockStringCompilation).
        if (in.compile_strings_refusal())
            return js::Value::number(0);
    }
    double delay = 0;
    if (args.size() > 1) {
        std::optional<double> const number = interpreter.to_number(args[1]);
        if (!number)
            return std::nullopt;
        delay = *number;
    }
    if (!std::isfinite(delay) || delay < 0)
        delay = 0;
    std::vector<js::Value> arguments;
    for (std::size_t i = 2; i < args.size(); ++i)
        arguments.push_back(args[i]);
    return js::Value::number(schedule_timer(in, handler, delay, arguments, repeat ? std::max(delay, 0.0) : -1, false));
}

Native clear_timer(js::Interpreter& interpreter, Args args)
{
    Realm::Internals& in = internals_of(interpreter);
    js::Value const id_value = js::argument(args, 0);
    if (id_value.is_nullish())
        return js::Value::undefined();
    std::optional<double> const id = interpreter.to_number(id_value);
    if (!id)
        return std::nullopt;
    // Only this window's own timers: the agent keeps every realm's.
    auto const it = std::find_if(in.agent.timers.begin(), in.agent.timers.end(),
        [&](Timer const& timer) { return timer.owner == &in && static_cast<double>(timer.id) == *id; });
    if (it != in.agent.timers.end())
        in.agent.timers.erase(it);
    return js::Value::undefined();
}

// --- Location ----------------------------------------------------------------------------

// The realm of the script that asks a Location to navigate: the incumbent
// realm, whose document HTML's "Location-object navigate" takes as the source
// the sandbox is asked about. The href setter parses the URL against the
// entry settings object's base URL, which the interpreter does not track; the
// incumbent realm's document stands in for it, and differs only when script
// of one realm calls a function of another that sets the Location.
Realm::Internals& navigating_realm(js::Interpreter& interpreter)
{
    js::RealmRecord* const incumbent = interpreter.incumbent_realm();
    if (incumbent != nullptr && incumbent->host_defined != nullptr)
        return static_cast<Realm*>(incumbent->host_defined)->internals();
    return internals_of(interpreter);
}

// HTML §7.2.2.1's "check if a window feature is set": the features string
// tokenized into names and values — a name alone is set, and a value of
// "yes", "true" or a number other than zero sets it.
bool window_feature_set(std::string_view features, std::string_view name)
{
    std::size_t at = 0;
    auto const separator = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == ',' || c == '='; };
    while (at < features.size()) {
        while (at < features.size() && separator(features[at]))
            ++at;
        std::size_t const name_start = at;
        while (at < features.size() && !separator(features[at]))
            ++at;
        std::string token(features.substr(name_start, at - name_start));
        for (char& c : token)
            c = static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
        while (at < features.size() && (features[at] == ' ' || features[at] == '\t' || features[at] == '\n' || features[at] == '\r' || features[at] == '\f'))
            ++at;
        std::string value;
        if (at < features.size() && features[at] == '=') {
            ++at;
            while (at < features.size() && (features[at] == ' ' || features[at] == '\t' || features[at] == '\n' || features[at] == '\r' || features[at] == '\f' || features[at] == '='))
                ++at;
            std::size_t const value_start = at;
            while (at < features.size() && !separator(features[at]))
                ++at;
            value = std::string(features.substr(value_start, at - value_start));
            for (char& c : value)
                c = static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
        }
        if (token == name) {
            if (value.empty() || value == "yes" || value == "true")
                return true;
            char* end = nullptr;
            long const number = std::strtol(value.c_str(), &end, 10);
            return end != value.c_str() && number != 0;
        }
    }
    return false;
}

// HTML §7.3.1's "find a navigable by target name": this window and the
// frames under it in tree order, then each window above with the frames
// under it; null when no window has the name.
Realm::Internals* find_named_below(Realm::Internals& in, std::string const& name)
{
    if (std::string const* const own = in.navigable_target_name(); own && *own == name)
        return &in;
    for (ChildFrame const* const child : child_navigables(in)) {
        if (!child->realm)
            continue;
        if (Realm::Internals* const found = find_named_below(child->realm->internals(), name))
            return found;
    }
    return nullptr;
}

Realm::Internals* find_navigable_by_name(Realm::Internals& from, std::string const& name)
{
    for (Realm::Internals* in = &from; in != nullptr; in = in->parent_realm) {
        if (Realm::Internals* const found = find_named_below(*in, name))
            return found;
    }
    return nullptr;
}

// HTML's "Location-object navigate" of the Location's own realm, at the ask of
// the script running; a navigation its sandbox refuses is a SecurityError.
Native navigate_location(js::Interpreter& interpreter, net::Url const& url, NavigationManner how = {})
{
    Realm::Internals& in = internals_of(interpreter);
    // It takes the place of a form's navigation still waiting, as in every
    // engine.
    std::erase_if(in.agent.planned_submissions, [&in](auto const& planned) { return planned.first.second == &in.main_world(); });
    how.script = true;
    if (!in.navigate_from_location(url, navigating_realm(interpreter), how))
        return in.throw_dom_exception("SecurityError", "A sandboxed document may not navigate this window.");
    return js::Value::undefined();
}

// Whether a window's document is still shown in a page (HTML's fully active).
bool shown_somewhere(Realm::Internals& in)
{
    for (Realm::Internals const* at = &in.main_world(); at != nullptr; at = at->parent_realm) {
        if (at->ended || at->discarded)
            return false;
    }
    return true;
}

// What every member of a History throws once its document is gone.
Native no_history(js::Interpreter& interp)
{
    return internals_of(interp).throw_dom_exception("SecurityError", "The document of this History object is not shown anywhere.");
}

// HTML's "can have its URL rewritten": what pushState and replaceState may
// make of a document's address without another document behind it.
bool may_become(net::Url const& from, net::Url const& to)
{
    if (from.scheme != to.scheme || from.username != to.username || from.password != to.password
        || from.host_with_port() != to.host_with_port())
        return false;
    if (to.scheme == "http" || to.scheme == "https")
        return true;
    if (from.serialize_path() != to.serialize_path())
        return false;
    return to.scheme == "file" || from.query == to.query;
}

// Sets one part of the URL and navigates to the result.
Native set_url_part(js::Interpreter& interpreter, std::string_view part, js::Value const& value, NavigationManner how = {})
{
    Realm::Internals& in = internals_of(interpreter);
    std::optional<std::string> const text = in.to_utf8(value);
    if (!text)
        return std::nullopt;
    // A window whose document is gone has nowhere to go.
    if (!shown_somewhere(in))
        return js::Value::undefined();
    net::Url url = in.url;
    if (part == "href") {
        // The href setter, which assign, replace and the window's location
        // setter share: the URL parsed against the base URL of the document
        // whose script was entered, one that does not parse a SyntaxError.
        Realm::Internals* const entered = in.agent.entry_realm;
        std::optional<net::Url> const parsed = net::parse_url(*text, &(entered != nullptr ? *entered : navigating_realm(interpreter)).base_url());
        if (!parsed)
            return in.throw_dom_exception("SyntaxError", "'" + *text + "' is not a valid URL.");
        return navigate_location(interpreter, *parsed, how);
    }
    if (part == "hash") {
        std::string_view const fragment = std::string_view(*text).substr(text->starts_with('#') ? 1 : 0);
        if (fragment.empty())
            url.fragment = "";
        else
            net::apply_url_setter(url, net::UrlPart::Hash, fragment);
        // The fragment the URL already has navigates nowhere.
        if (url.fragment == in.url.fragment)
            return js::Value::undefined();
    } else if (part == "protocol") {
        // What cannot be a scheme is an error; and only a page of the web
        // is gone to.
        std::string const scheme = text->substr(0, text->find(':'));
        std::string plain;
        for (char const c : scheme) {
            if (c != '\t' && c != '\n' && c != '\r')
                plain += c;
        }
        bool valid = !plain.empty() && std::isalpha(static_cast<unsigned char>(plain.front())) != 0;
        for (char const c : plain)
            valid = valid && (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '+' || c == '-' || c == '.');
        if (!valid)
            return in.throw_dom_exception("SyntaxError", "'" + *text + "' is not a valid protocol.");
        net::apply_url_setter(url, net::UrlPart::Protocol, plain);
        if (url.scheme != "http" && url.scheme != "https")
            return js::Value::undefined();
    } else {
        if (url.has_opaque_path && part != "search")
            return js::Value::undefined();
        net::apply_url_setter(url,
            part == "host"           ? net::UrlPart::Host
                : part == "hostname" ? net::UrlPart::Hostname
                : part == "port"     ? net::UrlPart::Port
                : part == "pathname" ? net::UrlPart::Pathname
                                     : net::UrlPart::Search,
            *text);
    }
    return navigate_location(interpreter, url);
}

std::string url_part(net::Url const& url, std::string_view part)
{
    if (part == "href")
        return url.serialize();
    if (part == "protocol")
        return url.protocol();
    if (part == "host")
        return url.host_with_port();
    if (part == "hostname")
        return url.serialize_host();
    if (part == "port")
        return url.port_string();
    if (part == "pathname")
        return url.serialize_path();
    if (part == "search")
        return url.search();
    if (part == "hash")
        return url.hash();
    if (part == "origin")
        return url.serialize_origin();
    if (part == "username")
        return url.username;
    if (part == "password")
        return url.password;
    return "";
}

// --- URLSearchParams -----------------------------------------------------------------------

std::optional<SearchParamsObject*> this_params(js::Interpreter& interpreter, js::Value const& this_value)
{
    if (this_value.is_object()) {
        if (auto* params = dynamic_cast<SearchParamsObject*>(this_value.as_object()))
            return params;
    }
    return interpreter.throw_type_error("Illegal invocation");
}

std::optional<UrlObject*> this_url(js::Interpreter& interpreter, js::Value const& this_value)
{
    if (this_value.is_object()) {
        if (auto* url = dynamic_cast<UrlObject*>(this_value.as_object()))
            return url;
    }
    return interpreter.throw_type_error("Illegal invocation");
}

std::string percent_decode(std::string_view text)
{
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char const c = text[i];
        if (c == '+') {
            out += ' ';
        } else if (c == '%' && i + 2 < text.size() + 0 && i + 2 <= text.size() - 1 + 0) {
            auto const hex = [](char h) -> int {
                if (h >= '0' && h <= '9')
                    return h - '0';
                if (h >= 'a' && h <= 'f')
                    return h - 'a' + 10;
                if (h >= 'A' && h <= 'F')
                    return h - 'A' + 10;
                return -1;
            };
            int const high = hex(text[i + 1]);
            int const low = hex(text[i + 2]);
            if (high >= 0 && low >= 0) {
                out += static_cast<char>(high * 16 + low);
                i += 2;
            } else {
                out += c;
            }
        } else {
            out += c;
        }
    }
    return out;
}

std::string form_urlencode(std::string_view text)
{
    std::string out;
    for (char const c : text) {
        unsigned char const byte = static_cast<unsigned char>(c);
        if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '*' || byte == '-'
            || byte == '.' || byte == '_') {
            out += c;
        } else if (byte == ' ') {
            out += '+';
        } else {
            char buffer[4];
            std::snprintf(buffer, sizeof buffer, "%%%02X", byte);
            out += buffer;
        }
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> parse_query(std::string_view query)
{
    std::vector<std::pair<std::string, std::string>> pairs;
    if (query.starts_with('?'))
        query.remove_prefix(1);
    std::size_t start = 0;
    while (start <= query.size()) {
        std::size_t end = query.find('&', start);
        if (end == std::string_view::npos)
            end = query.size();
        std::string_view const piece = query.substr(start, end - start);
        if (!piece.empty()) {
            std::size_t const equals = piece.find('=');
            std::string const name = percent_decode(equals == std::string_view::npos ? piece : piece.substr(0, equals));
            std::string const value = percent_decode(equals == std::string_view::npos ? "" : piece.substr(equals + 1));
            pairs.emplace_back(name, value);
        }
        if (end == query.size())
            break;
        start = end + 1;
    }
    return pairs;
}

std::string serialize_query(std::vector<std::pair<std::string, std::string>> const& pairs)
{
    std::string out;
    for (auto const& [name, value] : pairs) {
        if (!out.empty())
            out += '&';
        out += form_urlencode(name) + "=" + form_urlencode(value);
    }
    return out;
}

// Writes a params list back to the URL it belongs to (§6.2 "update").
void update_owner(SearchParamsObject& params)
{
    if (!params.owner)
        return;
    std::string const query = serialize_query(params.pairs);
    params.owner->url.query = query.empty() ? std::nullopt : std::optional<std::string>(query);
}

// PerformanceTiming's document milestones (Navigation Timing 1), by the datum
// each getter carries: epoch ms, 0 for one not reached.
constexpr std::string_view document_milestones[] = { "domInteractive", "domContentLoadedEventStart", "domContentLoadedEventEnd", "domComplete",
    "loadEventStart", "loadEventEnd" };

Native legacy_milestone(js::Interpreter& interp, js::Value const&, Args)
{
    Realm::Internals& in = internals_of(interp);
    js::NativeFunction const* const accessor = interp.active_native();
    std::uint32_t const index = accessor != nullptr && accessor->spec() != nullptr ? accessor->spec()->datum : 0;
    auto const& t = in.navigation_timing;
    double const at[] = { t.dom_interactive, t.dom_content_loaded_start, t.dom_content_loaded_end, t.dom_complete, t.load_start, t.load_end };
    double const since = index < std::size(at) ? at[index] : 0;
    return js::Value::number(since > 0 ? std::round(in.time_origin + since) : 0);
}

// --- Media queries -------------------------------------------------------------------------

}

css::MediaContext media_context(Realm::Internals& in)
{
    // The hooks speak CSS px; the evaluator's context is in device px.
    if (in.hooks.refresh_viewport)
        in.hooks.refresh_viewport();
    float const scale = in.hooks.device_scale > 0 ? in.hooks.device_scale : 1.0f;
    return css::MediaContext { in.hooks.viewport_width * scale, in.hooks.viewport_height * scale, scale };
}

namespace {

// A MediaQueryList: its query, and the answer its last change event (or its
// making) gave, which the next evaluation compares with.
class MediaQueryListObject final : public EventTargetObject {
public:
    MediaQueryListObject(js::Object* prototype, std::string the_media, bool matches)
        : EventTargetObject(prototype)
        , media(std::move(the_media))
        , last_matches(matches)
    {
    }
    std::string media;
    bool last_matches;
};

MediaQueryListObject* media_query_list_this(js::Interpreter& interp, js::Value const& this_value)
{
    auto* const self = this_value.is_object() ? dynamic_cast<MediaQueryListObject*>(this_value.as_object()) : nullptr;
    if (self == nullptr)
        interp.throw_type_error("Illegal invocation");
    return self;
}

// addListener(callback) is addEventListener("change", callback), and
// removeListener the same for its removal.
Native forward_listener(js::Interpreter& interp, js::Value const& this_value, Args args, std::string_view method)
{
    if (media_query_list_this(interp, this_value) == nullptr)
        return std::nullopt;
    js::Value const callback = js::argument(args, 0);
    if (callback.is_null())
        return js::Value::undefined();
    std::optional<js::Value> const function = interp.get(js::Value::object(internals_of(interp).prototype("EventTarget")), method);
    if (!function)
        return std::nullopt;
    js::Interpreter::Roots const roots(interp);
    js::Value const arguments[] = { interp.root(internals_of(interp).string("change")), callback };
    if (!interp.call(*function, this_value, arguments))
        return std::nullopt;
    return js::Value::undefined();
}

// "Evaluate media queries and report changes" (CSSOM View §4.2): each list
// whose answer is not the one it last gave hears change, in the order the
// lists were made.
void evaluate_media_queries(Realm::Internals& in)
{
    if (in.media_query_lists.empty() || in.ended)
        return;
    Realm::Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    css::MediaContext const context = media_context(in);
    std::vector<EventTargetObject*> const lists = in.media_query_lists;
    js::Interpreter::Roots const roots(in.interpreter);
    for (EventTargetObject* const kept : lists) {
        in.interpreter.root(js::Value::object(kept));
        auto& list = static_cast<MediaQueryListObject&>(*kept);
        bool const matches = css::media_query_matches(list.media, context);
        if (matches == list.last_matches)
            continue;
        list.last_matches = matches;
        if (list.listeners.empty() && list.handlers.empty())
            continue;
        EventObject* const event = in.new_event("MediaQueryListEvent", "change", false, false);
        in.interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        event->members = { js::Value::boolean(matches), in.string(list.media) };
        in.dispatch(*event, &list);
    }
}

// A plain object with these string properties.
js::Object* object_with(Realm::Internals& in, std::vector<std::pair<std::string_view, js::Value>> const& properties)
{
    js::Heap::NoCollect const guard(in.interpreter.heap());
    js::Object* object = in.interpreter.new_object();
    for (auto const& [name, value] : properties)
        object->put(in.interpreter.key(name), value);
    return object;
}

std::string platform_name()
{
#if defined(_WIN32)
    return "Win32";
#elif defined(__APPLE__)
    return "MacIntel";
#else
    return "Linux x86_64";
#endif
}

// The elements a name picks out for the window (HTML's named access on the
// Window object): an element whose id is the name, and an embed, form,
// img or object whose name attribute is, in tree order.
void collect_named(dom::Node& node, std::string_view name, std::vector<dom::Node*>& out)
{
    for (dom::Node* const child : node.children()) {
        if (child->is_element()) {
            auto const& element = static_cast<dom::Element const&>(*child);
            // HTML's text says "HTML elements" for the id; Chrome and Firefox
            // both answer for an element of any namespace (an <svg id>), and
            // the SVG tests reach their elements this way.
            dom::Attr const* const id = element.find_attribute("id");
            bool named = id && id->value == name;
            if (!named
                && (element.is_html("embed") || element.is_html("form") || element.is_html("img")
                    || element.is_html("object"))) {
                dom::Attr const* const attribute = element.find_attribute("name");
                named = attribute && attribute->value == name;
            }
            if (named)
                out.push_back(child);
        }
        collect_named(*child, name, out);
    }
}

// The window's named properties object (WebIDL §3.7.4): it stands between
// the window and Object.prototype and answers for the elements a name picks
// out — one as itself, several as an HTMLCollection — whenever neither the
// window nor anything up the chain past it has a property of that name, so
// the window's own members, Object.prototype's and every global a script
// declares come first. The tree is read at each lookup, and nothing can be
// defined on the object or deleted from it.
class WindowNamedProperties final : public js::Object {
public:
    WindowNamedProperties(js::Object* prototype, js::RealmRecord& record)
        : js::Object(prototype)
        , m_record(&record)
    {
        mark_uncacheable();
    }

    std::optional<js::PropertyDescriptor> get_own_property(js::PropertyKey const& key) const override
    {
        if (key.is_symbol())
            return std::nullopt;
        if (internals().realm_record->intrinsics.global->get_own_property(key))
            return std::nullopt;
        for (js::Object const* link = prototype(); link != nullptr; link = link->prototype()) {
            if (link->get_own_property(key))
                return std::nullopt;
        }
        std::string const name = key.is_index() ? std::to_string(key.as_index()) : key.as_atom()->to_utf8();
        if (name.empty())
            return std::nullopt;
        // A frame of the document by its name comes first, as its WindowProxy
        // (HTML §7.2.2.3, the child navigables' target names); then the
        // elements the name picks out.
        if (js::Object* const child = named_child(internals(), name))
            return js::PropertyDescriptor::data(js::Value::object(child), js::Writable | js::Configurable);
        std::vector<dom::Node*> found;
        collect_named(*internals().document, name, found);
        if (found.empty())
            return std::nullopt;
        js::Value value;
        if (found.size() == 1) {
            value = js::Value::object(internals().wrap(*found.front()));
        } else {
            // Made with this window's intrinsics, whichever realm asked.
            js::Interpreter::RealmScope const own_realm(internals().interpreter, internals().realm_record);
            js::Interpreter::Roots const roots(internals().interpreter);
            value = internals().interpreter.root(node_list(internals(), found));
            value.as_object()->set_prototype(internals().prototype("HTMLCollection"));
            // Held until the next lookup: the collection is new, and whoever
            // asked has not stored it anywhere the collector can see yet.
            m_last_collection = value;
        }
        return js::PropertyDescriptor::data(value, js::Writable | js::Configurable);
    }

    bool define_own_property(js::PropertyKey const&, js::PropertyDescriptor const&) override { return false; }
    bool delete_property(js::PropertyKey const&) override { return false; }

    void trace(js::Tracer& tracer) override
    {
        js::Object::trace(tracer);
        tracer.visit(m_record);
        tracer.visit(m_last_collection);
    }

private:
    // The window's realm through its record, which outlives the realm: an
    // ended frame's window answers from the agent's stand-in, from nothing.
    Realm::Internals& internals() const { return static_cast<Realm*>(m_record->host_defined)->internals(); }
    js::RealmRecord* m_record;
    mutable js::Value m_last_collection;
};

// A [Replaceable] attribute's setter (WebIDL §3.7.6): the window gets a data
// property of its own by that name, in the accessor's place.
js::NativeFunction::Callback replaceable(std::string_view name)
{
    std::string const property(name);
    return [property](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        interp.global()->put(interp.key(property), js::argument(args, 0), js::default_attributes);
        return js::Value::undefined();
    };
}

// A version 4 UUID in its string form (RFC 9562 §5.4): what crypto.randomUUID
// answers and what a blob: URL is named by.
std::string random_uuid()
{
    std::random_device device;
    std::uniform_int_distribution<int> digit(0, 15);
    std::string out;
    static constexpr std::string_view pattern = "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx";
    for (char const c : pattern) {
        if (c == 'x')
            out += "0123456789abcdef"[digit(device)];
        else if (c == 'y')
            out += "89ab"[digit(device) % 4];
        else
            out += c;
    }
    return out;
}

} // namespace

Realm::Internals* choose_navigable(Realm::Internals& in, std::string const& target)
{
    // HTML §7.3.1.7 "the rules for choosing a navigable": this one, its
    // parent, its top, one by name, or null for a new one.
    if (target.empty() || ascii_ci_equals(target, "_self"))
        return &in;
    if (ascii_ci_equals(target, "_parent"))
        return in.parent_realm ? in.parent_realm : &in;
    if (ascii_ci_equals(target, "_top")) {
        Realm::Internals* top = &in;
        while (top->parent_realm)
            top = top->parent_realm;
        return top;
    }
    return ascii_ci_equals(target, "_blank") ? nullptr : find_navigable_by_name(in, target);
}

void open_window_for(Realm::Internals& in, net::Url const& url, bool noreferrer, std::shared_ptr<net::PostedForm const> const& post)
{
    if ((in.sandbox_flags & sandboxing::auxiliary_navigation) != 0 || !in.hooks.open_window) {
        in.console("info", "New window blocked: " + url.serialize());
        return;
    }
    // A window opens from a gesture of the reader's, unless they have said
    // the site may open them unasked, or may open none.
    int const popups = in.hooks.site_permission ? in.hooks.site_permission("popups") : 0;
    if (popups < 0) {
        in.console("info", "New window blocked: you have this site's pop-ups blocked (" + url.serialize() + ")");
        return;
    }
    if (popups == 0 && !has_transient_activation(in)) {
        in.console("info", "New window blocked: not from a gesture of the reader's (" + url.serialize() + ")");
        return;
    }
    // Such a window has no opener (HTML §4.6.6: target=_blank implies noopener).
    consume_activation(in);
    in.hooks.open_window(url, noreferrer, nullptr, post);
}

void follow_hyperlink(Realm::Internals& in, net::Url const& url, std::string const& target, bool noreferrer)
{
    // HTML §7.4.2 "follow the hyperlink".
    if (Realm::Internals* const chosen = choose_navigable(in, target)) {
        if (!chosen->navigate_from_location(url, in))
            in.console("info", "A sandboxed document may not navigate that window: " + url.serialize());
        return;
    }
    open_window_for(in, url, noreferrer, nullptr);
}

// --- install_window ---------------------------------------------------------------------------------

Native empty_iterator(js::Interpreter& interp, js::Value const&, Args)
{
    js::Interpreter::Roots const roots(interp);
    js::Value const array = interp.root(js::Value::object(interp.new_array()));
    std::optional<js::Value> const method = interp.get(array, js::PropertyKey::symbol(interp.atoms().symbol_iterator));
    if (!method)
        return std::nullopt;
    return interp.call(*method, array, std::span<js::Value const>());
}

bool apply_url_part(net::Url& target, std::string_view part, std::string const& text)
{
    if (part == "href") {
        std::optional<net::Url> parsed = net::parse_url(text);
        if (!parsed)
            return false;
        target = std::move(*parsed);
        return true;
    }
    static constexpr std::pair<std::string_view, net::UrlPart> parts[] = { { "protocol", net::UrlPart::Protocol },
        { "username", net::UrlPart::Username }, { "password", net::UrlPart::Password }, { "host", net::UrlPart::Host },
        { "hostname", net::UrlPart::Hostname }, { "port", net::UrlPart::Port }, { "pathname", net::UrlPart::Pathname },
        { "search", net::UrlPart::Search }, { "hash", net::UrlPart::Hash } };
    for (auto const& [name, which] : parts) {
        if (name == part) {
            net::apply_url_setter(target, which, text);
            break;
        }
    }
    return true;
}

namespace {

// navigator.plugins and navigator.mimeTypes (HTML §8.9.1.6): with a PDF
// viewer, the five PDF plugins and the two PDF MIME types every engine
// lists, in that order, each the same object on every read. A Plugin's
// items are the MIME types, and each MIME type's enabledPlugin is the
// first plugin. The lists are fixed, so the prototypes answer by which of
// the realm's kept objects `this` is.
constexpr std::string_view pdf_plugin_names[] = { "PDF Viewer", "Chrome PDF Viewer", "Chromium PDF Viewer",
    "Microsoft Edge PDF Viewer", "WebKit built-in PDF" };
constexpr std::string_view pdf_mime_types[] = { "application/pdf", "text/pdf" };

struct PdfPlugins {
    js::Object* plugin_array = nullptr;
    js::Object* mime_type_array = nullptr;
    std::array<js::Object*, 5> plugins {};
    std::array<js::Object*, 2> mime_types {};
};

PdfPlugins pdf_plugins(js::Interpreter& interp)
{
    Realm::Internals& in = internals_of(interp);
    auto const kept_as = [&in](std::string const& key) -> js::Object* {
        auto const it = in.same_objects.find(key);
        return it == in.same_objects.end() ? nullptr : it->second;
    };
    PdfPlugins out;
    if (js::Object* const kept = kept_as("navigator.plugins")) {
        out.plugin_array = kept;
        out.mime_type_array = kept_as("navigator.mimeTypes");
        for (std::size_t i = 0; i < out.plugins.size(); ++i)
            out.plugins[i] = kept_as("navigator.plugins." + std::to_string(i));
        for (std::size_t i = 0; i < out.mime_types.size(); ++i)
            out.mime_types[i] = kept_as("navigator.mimeTypes." + std::to_string(i));
        return out;
    }
    js::Interpreter::Roots const roots(interp);
    auto const make = [&](std::string_view interface) {
        js::Object* const made = interp.heap().allocate<PlainPlatformObject>(in.prototype(interface), in.realm_record);
        interp.root(js::Value::object(made));
        return made;
    };
    out.plugin_array = make("PluginArray");
    out.mime_type_array = make("MimeTypeArray");
    for (js::Object*& plugin : out.plugins)
        plugin = make("Plugin");
    for (js::Object*& mime : out.mime_types)
        mime = make("MimeType");
    constexpr std::uint8_t indexed = js::Enumerable | js::Configurable;
    constexpr std::uint8_t named = js::Configurable;
    for (std::size_t i = 0; i < out.plugins.size(); ++i) {
        out.plugin_array->put(interp.key(std::to_string(i)), js::Value::object(out.plugins[i]), indexed);
        for (std::size_t m = 0; m < out.mime_types.size(); ++m)
            out.plugins[i]->put(interp.key(std::to_string(m)), js::Value::object(out.mime_types[m]), indexed);
    }
    for (std::size_t i = 0; i < out.plugins.size(); ++i)
        out.plugin_array->put(interp.key(pdf_plugin_names[i]), js::Value::object(out.plugins[i]), named);
    for (std::size_t m = 0; m < out.mime_types.size(); ++m) {
        out.mime_type_array->put(interp.key(std::to_string(m)), js::Value::object(out.mime_types[m]), indexed);
        out.mime_type_array->put(interp.key(pdf_mime_types[m]), js::Value::object(out.mime_types[m]), named);
        for (js::Object* const plugin : out.plugins)
            plugin->put(interp.key(pdf_mime_types[m]), js::Value::object(out.mime_types[m]), named);
    }
    in.same_objects.emplace("navigator.plugins", out.plugin_array);
    in.same_objects.emplace("navigator.mimeTypes", out.mime_type_array);
    for (std::size_t i = 0; i < out.plugins.size(); ++i)
        in.same_objects.emplace("navigator.plugins." + std::to_string(i), out.plugins[i]);
    for (std::size_t i = 0; i < out.mime_types.size(); ++i)
        in.same_objects.emplace("navigator.mimeTypes." + std::to_string(i), out.mime_types[i]);
    return out;
}

template<std::size_t N>
std::optional<std::size_t> which_of(std::array<js::Object*, N> const& kept, js::Value const& this_value)
{
    for (std::size_t i = 0; i < N; ++i) {
        if (this_value.is_object() && this_value.as_object() == kept[i])
            return i;
    }
    return std::nullopt;
}

void install_pdf_plugins(Realm::Internals& in, js::Object& navigator_proto)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* const plugin_array = define_interface(in, "PluginArray", nullptr);
    js::Object* const plugin = define_interface(in, "Plugin", nullptr);
    js::Object* const mime_type_array = define_interface(in, "MimeTypeArray", nullptr);
    js::Object* const mime_type = define_interface(in, "MimeType", nullptr);
    define_getter(in, navigator_proto, "plugins", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return js::Value::object(pdf_plugins(interp).plugin_array);
    });
    define_getter(in, navigator_proto, "mimeTypes", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return js::Value::object(pdf_plugins(interp).mime_type_array);
    });
    // The arrays: length, item(), namedItem(), and refresh(), which has
    // nothing to find again.
    define_getter(in, *plugin_array, "length", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(5); });
    define_getter(in, *mime_type_array, "length", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(2); });
    define_getter(in, *plugin, "length", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(2); });
    define_operation(interpreter, *plugin_array, "refresh", 0, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::undefined(); });
    define_operation(interpreter, *plugin_array, "item", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        PdfPlugins const lists = pdf_plugins(interp);
        return *index >= 0 && *index < 5 ? js::Value::object(lists.plugins[static_cast<std::size_t>(*index)]) : js::Value::null();
    });
    for (js::Object* const list : { mime_type_array, plugin }) {
        define_operation(interpreter, *list, "item", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            std::optional<double> const index = interp.to_number(js::argument(args, 0));
            if (!index)
                return std::nullopt;
            PdfPlugins const lists = pdf_plugins(interp);
            return *index >= 0 && *index < 2 ? js::Value::object(lists.mime_types[static_cast<std::size_t>(*index)]) : js::Value::null();
        });
        define_operation(interpreter, *list, "namedItem", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            std::optional<std::string> const name = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!name)
                return std::nullopt;
            PdfPlugins const lists = pdf_plugins(interp);
            for (std::size_t m = 0; m < 2; ++m) {
                if (*name == pdf_mime_types[m])
                    return js::Value::object(lists.mime_types[m]);
            }
            return js::Value::null();
        });
    }
    define_operation(interpreter, *plugin_array, "namedItem", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        std::optional<std::string> const name = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        PdfPlugins const lists = pdf_plugins(interp);
        for (std::size_t i = 0; i < 5; ++i) {
            if (*name == pdf_plugin_names[i])
                return js::Value::object(lists.plugins[i]);
        }
        return js::Value::null();
    });
    // A plugin: its name, and the description and file name all five share.
    define_getter(in, *plugin, "name", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<std::size_t> const i = which_of(pdf_plugins(interp).plugins, this_value);
        if (!i)
            return interp.throw_type_error("Illegal invocation");
        return internals_of(interp).string(pdf_plugin_names[*i]);
    });
    define_getter(in, *plugin, "description", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return internals_of(interp).string("Portable Document Format");
    });
    define_getter(in, *plugin, "filename", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return internals_of(interp).string("internal-pdf-viewer");
    });
    // A MIME type: its type, description and suffixes, and the first plugin.
    define_getter(in, *mime_type, "type", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<std::size_t> const m = which_of(pdf_plugins(interp).mime_types, this_value);
        if (!m)
            return interp.throw_type_error("Illegal invocation");
        return internals_of(interp).string(pdf_mime_types[*m]);
    });
    define_getter(in, *mime_type, "description", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return internals_of(interp).string("Portable Document Format");
    });
    define_getter(in, *mime_type, "suffixes", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return internals_of(interp).string("pdf");
    });
    define_getter(in, *mime_type, "enabledPlugin", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return js::Value::object(pdf_plugins(interp).plugins[0]);
    });
}

}

std::string const& agent_cluster_of(Realm::Internals& in)
{
    if (in.world_of != nullptr)
        return agent_cluster_of(*in.world_of);
    if (!in.agent_cluster.empty())
        return in.agent_cluster;
    // The documents above this one were here first, and their origins' keys
    // with them.
    if (in.parent_realm != nullptr)
        agent_cluster_of(*in.parent_realm);
    Origin const origin = document_origin(in);
    std::string const own = in.origin_url.serialize_origin();
    if (own == "null") {
        in.agent_cluster = "opaque " + std::to_string(origin.opaque_id);
        in.origin_keyed = true;
        return in.agent_cluster;
    }
    Realm::Internals const* top = &in;
    while (top->parent_realm != nullptr)
        top = top->parent_realm;
    if (top->hooks.cross_origin_isolated) {
        in.agent_cluster = own;
        in.origin_keyed = true;
        return in.agent_cluster;
    }
    auto const [entry, first] = in.agent.cluster_keys.try_emplace(own);
    if (first) {
        std::string const host = in.origin_url.serialize_host();
        std::string const domain = net::registrable_domain(host);
        bool const wanted = secure_context(in) && in.hooks.policy != nullptr && in.hooks.policy->wants_own_cluster();
        entry->second = wanted ? own : "site " + in.origin_url.scheme + "://" + (domain.empty() ? host : domain);
    }
    in.agent_cluster = entry->second;
    in.origin_keyed = in.agent_cluster == own;
    return in.agent_cluster;
}

bool secure_context(Realm::Internals const& in)
{
    // A worker's is its owner's (a blob: or data: worker's URL says nothing
    // of it). An extension's pages are secure, and so is this machine itself.
    net::Url const& url = in.worker != nullptr ? in.origin_url : in.url;
    bool const secure = url.scheme == "https" || url.scheme == "file" || url.scheme == "chrome-extension" || url.scheme == "moz-extension"
        || url.host == "localhost" || url.host == "127.0.0.1" || url.host == "[::1]";
    // A frame is as secure as the page at the top (HTML §8.1.3.2, "secure
    // context").
    if (in.worker == nullptr && in.parent_realm != nullptr)
        return secure_context(*in.parent_realm);
    return secure || url.scheme == "about" || (url.scheme == "blob" && in.origin_url.scheme == "https");
}

void install_window(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    js::Object* global = interpreter.global();
    // The window's prototype chain (WebIDL §3.7.4, HTML §7.2.2.3): the window,
    // Window.prototype, the named properties object, EventTarget.prototype,
    // Object.prototype. Window's members are the window's own, as a [Global]
    // interface's are; Window.prototype holds its constructor and its tag.
    js::Object* const window_proto = define_interface(in, "Window", nullptr);
    window_proto->set_prototype(interpreter.heap().allocate<WindowNamedProperties>(in.prototype("EventTarget"), *in.realm_record));
    global->set_prototype(window_proto);

    // window, self and frames are the window's WindowProxy; parent and top
    // the WindowProxy of the window its frame is in and of the frame tree's
    // top, whatever their origin, or null once its frame is gone (HTML
    // §7.2.2). length counts its document's frames, which the WindowProxy
    // shows by index.
    js::NativeFunction::Callback const window_proxy = [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return js::Value::object(interp.global_this());
    };
    define_getter(in, *global, "window", window_proxy);
    define_getter(in, *global, "self", window_proxy, replaceable("self"));
    define_getter(in, *global, "frames", window_proxy, replaceable("frames"));
    define_getter(
        in, *global, "parent",
        [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            if (internals.ended || internals.discarded)
                return js::Value::null();
            return js::Value::object(internals.parent_realm ? internals.parent_realm->in_world_of(internals).window_proxy() : internals.window_proxy());
        },
        replaceable("parent"));
    define_getter(in, *global, "top", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        Realm::Internals* at = &internals;
        if (at->ended || at->discarded)
            return js::Value::null();
        while (at->parent_realm != nullptr)
            at = at->parent_realm;
        return js::Value::object(at->in_world_of(internals).window_proxy());
    });
    define_getter(in, *global, "document", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        return js::Value::object(internals.wrap(*internals.document));
    });
    // name is the target name of the window's navigable: none to read or to
    // set once the window has no navigable (HTML §7.2.2). The value is still
    // converted first, and a conversion that throws still throws (WebIDL
    // §3.7.6).
    define_getter(
        in, *global, "name",
        [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            std::string const* const target_name = internals_of(interp).navigable_target_name();
            return internals_of(interp).string(target_name ? *target_name : std::string());
        },
        [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            if (std::string* const target_name = internals_of(interp).navigable_target_name())
                *target_name = *text;
            return js::Value::undefined();
        });
    global->put(interpreter.key("status"), in.string(""), js::default_attributes);
    define_getter(in, *global, "closed", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals const& internals = internals_of(interp);
        return js::Value::boolean(internals.ended || internals.discarded);
    });
    define_getter(
        in, *global, "length",
        [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            return js::Value::number(static_cast<double>(child_navigables(internals_of(interp)).size()));
        },
        replaceable("length"));
    define_getter(
        in, *global, "opener",
        // The window that opened this one's tab, unless it was opened with
        // noopener, a policy cut them apart, or a script set it to null
        // (HTML §7.2.2.1: null disowns; anything else replaces it).
        [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::shared_ptr<OpenerLink> const& link = internals.hooks.opener;
            if (!link || link->severed.load() || internals.parent_realm != nullptr)
                return js::Value::null();
            return remote_window(internals, link, OpenerLink::opener_side);
        },
        [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            js::Value const value = js::argument(args, 0);
            if (value.is_null() && internals.hooks.opener && internals.parent_realm == nullptr) {
                internals.hooks.opener->severed.store(true);
                return js::Value::undefined();
            }
            interp.global()->put(interp.key("opener"), value, js::default_attributes);
            return js::Value::undefined();
        });
    define_getter(in, *global, "frameElement", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        // The iframe this window is shown in, as its own document's realm
        // wraps it, when that document has this one's origin.
        Realm::Internals& internals = internals_of(interp);
        Realm::Internals* const parent_internals = internals.parent_realm;
        if (!parent_internals || !internals.frame_element
            || !same_origin_domain(snapshot_of(internals), snapshot_of(parent_internals->in_world_of(internals))))
            return js::Value::null();
        return js::Value::object(parent_internals->in_world_of(internals).wrap(*internals.frame_element));
    });
    define_getter(in, *global, "origin", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        // The document's origin, which an srcdoc or about:blank document
        // inherits: not what its URL alone would say.
        return internals_of(interp).string(internals_of(interp).origin_url.serialize_origin());
    });
    define_getter(in, *global, "originAgentCluster", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp).main_world();
        agent_cluster_of(internals);
        return js::Value::boolean(internals.origin_keyed);
    });
    define_getter(in, *global, "crossOriginIsolated", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return js::Value::boolean(internals_of(interp).hooks.cross_origin_isolated);
    });
    define_getter(in, *global, "isSecureContext", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return js::Value::boolean(secure_context(internals_of(interp)));
    });
    define_getter(in, *global, "innerWidth", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        HostHooks& hooks = internals_of(interp).hooks;
        if (hooks.refresh_viewport)
            hooks.refresh_viewport();
        // A long (CSSOM View §4): whole CSS px, where a zoom or a display's
        // scale leaves the viewport a part of one over.
        return js::Value::number(std::round(static_cast<double>(hooks.viewport_width)));
    });
    define_getter(in, *global, "innerHeight", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        HostHooks& hooks = internals_of(interp).hooks;
        if (hooks.refresh_viewport)
            hooks.refresh_viewport();
        return js::Value::number(std::round(static_cast<double>(hooks.viewport_height)));
    });
    define_getter(in, *global, "outerWidth", [](js::Interpreter& interp, js::Value const&, Args) -> Native { return js::Value::number(static_cast<double>(internals_of(interp).hooks.viewport_width)); });
    define_getter(in, *global, "outerHeight", [](js::Interpreter& interp, js::Value const&, Args) -> Native { return js::Value::number(static_cast<double>(internals_of(interp).hooks.viewport_height + 80)); });
    define_getter(in, *global, "devicePixelRatio", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        float const scale = internals_of(interp).hooks.device_scale;
        return js::Value::number(scale > 0 ? static_cast<double>(scale) : 1.0);
    });
    for (std::string_view const name : { "screenX", "screenY", "screenLeft", "screenTop" })
        define_getter(in, *global, name, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(0); });
    for (std::string_view const name : { "scrollX", "pageXOffset" }) {
        define_getter(in, *global, name, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            return js::Value::number(internals.hooks.scroll_position ? internals.hooks.scroll_position(*internals.document).first : 0);
        });
    }
    for (std::string_view const name : { "scrollY", "pageYOffset" }) {
        define_getter(in, *global, name, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            return js::Value::number(internals.hooks.scroll_position ? internals.hooks.scroll_position(*internals.document).second : 0);
        });
    }
    define_getter(in, *global, "event", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        js::Value const current = internals_of(interp).current_event;
        return current.is_object() ? current : js::Value::undefined();
    });
    // VisualViewport (Visual Viewport API), an EventTarget: the layout
    // viewport's size at scale 1, its scroll as the page offsets.
    js::Object* viewport_proto = define_interface(in, "VisualViewport", in.prototype("EventTarget"));
    define_getter(in, *viewport_proto, "width", [](js::Interpreter& interp, js::Value const&, Args) -> Native { return js::Value::number(static_cast<double>(internals_of(interp).hooks.viewport_width)); });
    define_getter(in, *viewport_proto, "height", [](js::Interpreter& interp, js::Value const&, Args) -> Native { return js::Value::number(static_cast<double>(internals_of(interp).hooks.viewport_height)); });
    define_getter(in, *viewport_proto, "scale", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(1); });
    for (std::string_view const name : { "offsetLeft", "offsetTop" })
        define_getter(in, *viewport_proto, name, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(0); });
    for (auto const& [name, vertical] : { std::pair { "pageLeft", false }, std::pair { "pageTop", true } }) {
        define_getter(in, *viewport_proto, name, [vertical](js::Interpreter& interp, js::Value const&, Args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::pair<int, int> const scroll
                = internals.hooks.scroll_position ? internals.hooks.scroll_position(*internals.document) : std::pair<int, int> { 0, 0 };
            return js::Value::number(vertical ? scroll.second : scroll.first);
        });
    }
    static constexpr std::string_view viewport_event_types[] = { "resize", "scroll", "scrollend" };
    define_event_handlers(in, *viewport_proto, viewport_event_types);
    define_getter(in, *global, "visualViewport", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        return js::Value::object(same_object(internals, "visualViewport", [&] {
            return internals.interpreter.heap().allocate<EventTargetObject>(internals.prototype("VisualViewport"));
        }));
    });

    // Timers.
    define_operation(interpreter, *global, "setTimeout", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native { return set_timer(interp, args, false); });
    define_operation(interpreter, *global, "setInterval", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native { return set_timer(interp, args, true); });
    define_operation(interpreter, *global, "clearTimeout", 0, [](js::Interpreter& interp, js::Value const&, Args args) -> Native { return clear_timer(interp, args); });
    define_operation(interpreter, *global, "clearInterval", 0, [](js::Interpreter& interp, js::Value const&, Args args) -> Native { return clear_timer(interp, args); });
    define_operation(interpreter, *global, "requestAnimationFrame", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        js::Value const callback = js::argument(args, 0);
        if (!js::Interpreter::is_callable(callback))
            return interp.throw_type_error("Failed to execute 'requestAnimationFrame' on 'Window': parameter 1 is not of type 'Function'.");
        return js::Value::number(request_animation_frame(internals_of(interp), callback));
    });
    define_operation(interpreter, *global, "cancelAnimationFrame", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        std::optional<double> const id = interp.to_number(js::argument(args, 0));
        if (!id)
            return std::nullopt;
        if (std::isfinite(*id))
            cancel_animation_frame(internals_of(interp), static_cast<int>(*id));
        return js::Value::undefined();
    });
    define_operation(interpreter, *global, "requestIdleCallback", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        js::Value const callback = js::argument(args, 0);
        if (!js::Interpreter::is_callable(callback))
            return interp.throw_type_error("Failed to execute 'requestIdleCallback' on 'Window': parameter 1 is not of type 'Function'.");
        Realm::Internals& internals = internals_of(interp);
        js::Interpreter::Roots const roots(interp);
        js::Object* deadline = object_with(internals, { { "didTimeout", js::Value::boolean(false) } });
        interp.root(js::Value::object(deadline));
        define_operation(interp, *deadline, "timeRemaining", 0, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(50); });
        std::vector<js::Value> const arguments = { js::Value::object(deadline) };
        return js::Value::number(schedule_timer(internals, callback, 1, arguments, -1, false));
    });
    define_operation(interpreter, *global, "cancelIdleCallback", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native { return clear_timer(interp, args); });
    define_operation(interpreter, *global, "queueMicrotask", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        js::Value const callback = js::argument(args, 0);
        if (!js::Interpreter::is_callable(callback))
            return interp.throw_type_error("Failed to execute 'queueMicrotask' on 'Window': parameter 1 is not of type 'Function'.");
        // One FIFO with the promise reactions (HTML §8.1.7.3 queues both
        // on the same microtask queue).
        interp.enqueue_microtask(callback, {});
        return js::Value::undefined();
    });

    // Dialogs and the rest of the window's methods.
    define_operation(interpreter, *global, "alert", 0, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const message = args.empty() ? std::optional<std::string>("") : internals.to_utf8(args[0]);
        if (!message)
            return std::nullopt;
        if (internals.may_show_dialogs())
            internals.ask_reader(HostHooks::DialogKind::Alert, *message, {});
        else
            internals.console("warn", "alert() ignored: this document may not show dialogs");
        return js::Value::undefined();
    });
    define_operation(interpreter, *global, "confirm", 0, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const message = args.empty() ? std::optional<std::string>("") : internals.to_utf8(args[0]);
        if (!message)
            return std::nullopt;
        if (internals.may_show_dialogs())
            return js::Value::boolean(internals.ask_reader(HostHooks::DialogKind::Confirm, *message, {}).accepted);
        internals.console("warn", "confirm() ignored: this document may not show dialogs");
        return js::Value::boolean(false);
    });
    define_operation(interpreter, *global, "prompt", 0, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const message = args.empty() ? std::optional<std::string>("") : internals.to_utf8(args[0]);
        if (!message)
            return std::nullopt;
        std::optional<std::string> const text = js::argument(args, 1).is_undefined() ? std::optional<std::string>("") : internals.to_utf8(args[1]);
        if (!text)
            return std::nullopt;
        if (internals.may_show_dialogs()) {
            HostHooks::DialogAnswer const answer = internals.ask_reader(HostHooks::DialogKind::Prompt, *message, *text);
            return answer.accepted ? internals.string(answer.text) : js::Value::null();
        }
        internals.console("warn", "prompt() ignored: this document may not show dialogs");
        return js::Value::null();
    });
    // close() (HTML §7.2.2.1): a top-level window a script opened is
    // script-closable, and its host closes its tab; any other is left open.
    define_operation(interpreter, *global, "close", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        if (internals.parent_realm == nullptr && (internals.hooks.opener || internals.hooks.closes_itself) && internals.hooks.close_window)
            internals.hooks.close_window();
        else if (internals.parent_realm == nullptr)
            internals.console("warn", "Scripts may close only the windows that were opened by them.");
        return js::Value::undefined();
    });
    define_operation(interpreter, *global, "focus", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        if (internals.parent_realm == nullptr && internals.hooks.focus_window)
            internals.hooks.focus_window();
        return js::Value::undefined();
    });
    for (std::string_view const name : { "print", "blur", "captureEvents", "releaseEvents" })
        define_operation(interpreter, *global, name, 0, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::undefined(); });
    // window.stop() (HTML §7.2.2): as far as this goes, a document still
    // being parsed is marked as one whose parser was aborted, which no
    // document.open() or document.write() reopens.
    define_operation(interpreter, *global, "stop", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        if (internals.ready_state == "loading")
            internals.parser_aborted = true;
        return js::Value::undefined();
    });
    for (std::string_view const name : { "moveTo", "moveBy", "resizeTo", "resizeBy" })
        define_operation(interpreter, *global, name, 2, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::undefined(); });
    // window.open (HTML §7.2.2.1, the window open steps, as far as this host
    // goes): the URL against the document's, about:blank for none, and the
    // target — _self, _parent and _top name a window here, and so does the
    // name of a frame found in this window's frames, theirs, and the
    // windows above (§7.3.1); that window navigates as this document
    // navigating it, and its proxy comes back, or null with noopener. An
    // empty name, _blank and a name found nowhere ask the host for a new
    // window, which opens only from the reader's gesture, and which no
    // script here reaches: null comes back, as it does with noopener.
    define_operation(interpreter, *global, "open", 0, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        auto const text = [&](std::size_t index) -> std::optional<std::string> {
            js::Value const value = js::argument(args, index);
            return value.is_undefined() ? std::optional<std::string>("") : internals.to_utf8(value);
        };
        std::optional<std::string> const url_text = text(0);
        if (!url_text)
            return std::nullopt;
        std::optional<std::string> const target = text(1);
        if (!target)
            return std::nullopt;
        std::optional<std::string> const features = text(2);
        if (!features)
            return std::nullopt;
        bool const noreferrer = window_feature_set(*features, "noreferrer");
        bool const noopener = noreferrer || window_feature_set(*features, "noopener");
        // Against the document's base URL: an srcdoc document's is the
        // document's it is in.
        std::optional<net::Url> const url
            = url_text->empty() ? net::parse_url("about:blank") : net::parse_url(*url_text, &internals.base_url());
        if (!url)
            return internals.throw_dom_exception("SyntaxError", "The URL given to window.open does not parse.");
        if (internals.page_unloading())
            return js::Value::null(); // a document being left opens nothing
        Realm::Internals* const chosen = target->empty() ? nullptr : choose_navigable(internals, *target);
        if (chosen) {
            if (!chosen->navigate_from_location(*url, internals, { .script = true }))
                return internals.throw_dom_exception("SecurityError", "A sandboxed document may not navigate this window.");
            return noopener ? js::Value::null() : js::Value::object(chosen->in_world_of(internals).window_proxy());
        }
        if ((internals.sandbox_flags & sandboxing::auxiliary_navigation) != 0) {
            internals.console("info", "window.open blocked: this document's sandbox allows no popups");
            return js::Value::null();
        }
        if (!internals.hooks.open_window) {
            internals.console("info", "window.open blocked: " + url->serialize());
            return js::Value::null();
        }
        int const popups = internals.hooks.site_permission ? internals.hooks.site_permission("popups") : 0;
        if (popups < 0) {
            internals.console("info", "window.open blocked: you have this site's pop-ups blocked (" + url->serialize() + ")");
            return js::Value::null();
        }
        if (popups == 0 && !has_transient_activation(internals)) {
            internals.console("info", "window.open blocked: not from a gesture of the reader's (" + url->serialize() + ")");
            return js::Value::null();
        }
        // A new window: its tab tied to this one's unless noopener, and its
        // remote window given back (HTML §7.2.2.1 step 14).
        std::shared_ptr<OpenerLink> link = noopener ? nullptr : make_opener_link();
        if (link) {
            {
                std::lock_guard<std::mutex> const lock(link->mutex);
                link->opener_origin = internals.origin_url.serialize_origin();
                link->opener_policy = internals.hooks.policy ? internals.hooks.policy->opener_policy() : net::OpenerPolicy::UnsafeNone;
            }
            link->attach(OpenerLink::opener_side, internals);
        }
        consume_activation(internals);
        internals.hooks.open_window(*url, noreferrer, link, nullptr);
        if (!link)
            return js::Value::null();
        return remote_window(internals, link, OpenerLink::opened_side);
    });
    define_operation(interpreter, *global, "reportError", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        internals_of(interp).report_uncaught(js::argument(args, 0), "reportError");
        return js::Value::undefined();
    });
    auto const scroll = [](bool relative) {
        return [relative](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<double> x;
            std::optional<double> y;
            js::Value const first = js::argument(args, 0);
            std::optional<ScrollMoves::Behavior> const behavior = scroll_behavior_argument(internals, first);
            if (!behavior)
                return std::nullopt;
            if (first.is_object()) {
                for (auto const& [name, out] : { std::pair { "left", &x }, std::pair { "top", &y } }) {
                    std::optional<js::Value> const value = interp.get(first, name);
                    if (!value)
                        return std::nullopt;
                    if (!value->is_undefined()) {
                        std::optional<double> const number = interp.to_number(*value);
                        if (!number)
                            return std::nullopt;
                        *out = std::isfinite(*number) ? *number : 0;
                    }
                }
            } else if (!args.empty()) {
                std::optional<double> const nx = interp.to_number(first);
                std::optional<double> const ny = interp.to_number(js::argument(args, 1));
                if (!nx || !ny)
                    return std::nullopt;
                x = std::isfinite(*nx) ? *nx : 0;
                y = std::isfinite(*ny) ? *ny : 0;
            }
            if (relative && internals.hooks.scroll_position) {
                std::pair<int, int> const current = internals.hooks.scroll_position(*internals.document);
                if (x)
                    *x += current.first;
                if (y)
                    *y += current.second;
            }
            scroll_to_place(internals, nullptr, x, y, *behavior, relative ? layout::SnapIntent::Way : layout::SnapIntent::Place);
            return js::Value::undefined();
        };
    };
    define_operation(interpreter, *global, "scrollTo", 0, scroll(false));
    define_operation(interpreter, *global, "scroll", 0, scroll(false));
    define_operation(interpreter, *global, "scrollBy", 0, scroll(true));
    define_operation(interpreter, *global, "atob", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> text = internals.to_utf8(js::argument(args, 0));
        if (!text)
            return std::nullopt;
        std::string stripped;
        for (char const c : *text) {
            if (c != ' ' && c != '\t' && c != '\n' && c != '\f' && c != '\r')
                stripped += c;
        }
        if (stripped.size() % 4 == 0 && stripped.ends_with("=="))
            stripped.resize(stripped.size() - 2);
        else if (stripped.size() % 4 == 0 && stripped.ends_with('='))
            stripped.pop_back();
        std::optional<std::vector<std::uint8_t>> const bytes = base64_decode(stripped);
        if (!bytes)
            return internals.throw_dom_exception("InvalidCharacterError", "The string to be decoded is not correctly encoded.");
        // Each byte is one code unit (a Latin-1 string).
        std::u16string units;
        for (std::uint8_t const byte : *bytes)
            units += static_cast<char16_t>(byte);
        return js::Value::string(interp.string(std::u16string_view(units)));
    });
    define_operation(interpreter, *global, "btoa", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<js::JsString*> const text = interp.to_string(js::argument(args, 0));
        if (!text)
            return std::nullopt;
        static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::u16string_view const units = (*text)->view();
        std::vector<std::uint8_t> bytes;
        for (char16_t const unit : units) {
            if (unit > 0xFF)
                return internals.throw_dom_exception("InvalidCharacterError", "The string to be encoded contains characters outside of the Latin1 range.");
            bytes.push_back(static_cast<std::uint8_t>(unit));
        }
        std::string out;
        for (std::size_t i = 0; i < bytes.size(); i += 3) {
            std::uint32_t chunk = static_cast<std::uint32_t>(bytes[i]) << 16;
            if (i + 1 < bytes.size())
                chunk |= static_cast<std::uint32_t>(bytes[i + 1]) << 8;
            if (i + 2 < bytes.size())
                chunk |= bytes[i + 2];
            out += alphabet[(chunk >> 18) & 63];
            out += alphabet[(chunk >> 12) & 63];
            out += i + 1 < bytes.size() ? alphabet[(chunk >> 6) & 63] : '=';
            out += i + 2 < bytes.size() ? alphabet[chunk & 63] : '=';
        }
        return internals.string(out);
    });
    define_operation(interpreter, *global, "structuredClone", 1, structured_clone);
    // matchMedia (CSSOM View §4.2): a MediaQueryList whose matches is the
    // query's answer now, and which hears change when that answer moves.
    define_operation(interpreter, *global, "matchMedia", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> query = internals.to_utf8(js::argument(args, 0));
        if (!query)
            return std::nullopt;
        bool const matches = css::media_query_matches(*query, media_context(internals));
        auto* list = interp.heap().allocate<MediaQueryListObject>(internals.prototype("MediaQueryList"), std::move(*query), matches);
        // The long list lets go of those nothing listens to: they can hear
        // no change, and their matches is answered when it is read.
        if (internals.media_query_lists.size() >= 64) {
            std::erase_if(internals.media_query_lists, [](EventTargetObject* kept) { return kept->listeners.empty() && kept->handlers.empty(); });
        }
        internals.media_query_lists.push_back(list);
        return js::Value::object(list);
    });
    js::Object* media_query_list = define_interface(in, "MediaQueryList", in.prototype("EventTarget"));
    define_getter(in, *media_query_list, "media", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        MediaQueryListObject* const self = media_query_list_this(interp, this_value);
        return self == nullptr ? Native(std::nullopt) : Native(internals_of(interp).string(self->media));
    });
    define_getter(in, *media_query_list, "matches", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        MediaQueryListObject* const self = media_query_list_this(interp, this_value);
        if (self == nullptr)
            return std::nullopt;
        return js::Value::boolean(css::media_query_matches(self->media, media_context(internals_of(interp))));
    });
    // addListener and removeListener: addEventListener("change") and its
    // removal under the old names.
    for (bool const adding : { true, false }) {
        define_operation(interpreter, *media_query_list, adding ? "addListener" : "removeListener", 1,
            adding ? +[](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native { return forward_listener(interp, this_value, args, "addEventListener"); }
                   : +[](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native { return forward_listener(interp, this_value, args, "removeEventListener"); });
    }
    static constexpr std::string_view media_query_list_event_types[] = { "change" };
    define_event_handlers(in, *media_query_list, media_query_list_event_types);
    define_operation(interpreter, *global, "getSelection", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return selection_of(internals_of(interp));
    });

    // Location (HTML §7.10): every member is the object's own and
    // unforgeable, and runs as the window whose Location `this` is, after the
    // security check, which the href setter and replace skip — another origin
    // may navigate a window. To another origin the object is exotic.
    js::Object* location_proto = define_interface(in, "Location", nullptr);
    js::Object* location_members = interpreter.new_object(location_proto);
    for (std::string_view const part : { "href", "origin", "protocol", "host", "hostname", "port", "pathname", "search", "hash" }) {
        std::string const part_name(part);
        js::NativeFunction* const getter = interpreter.new_native("get " + part_name, 0,
            location_member(
                [part_name](js::Interpreter& interp, js::Value const&, Args) -> Native {
                    Realm::Internals& internals = internals_of(interp);
                    static net::Url const nowhere = *net::parse_url("about:blank");
                    return internals.string(url_part(internals.main_world().unshown ? nowhere : internals.url, part_name));
                },
                false));
        js::NativeFunction* const setter = part == "origin" ? nullptr
                                                            : interpreter.new_native("set " + part_name, 1,
                                                                  location_member(
                                                                      [part_name](js::Interpreter& interp, js::Value const&, Args args) -> Native {
                                                                          return set_url_part(interp, part_name, js::argument(args, 0));
                                                                      },
                                                                      part == "href"));
        location_members->put_accessor(interpreter.key(part), getter, setter, js::Enumerable);
    }
    auto const location_method = [&interpreter, location_members](std::string_view name, int length, bool shown, js::NativeFunction::Callback callback) {
        js::NativeFunction* const function = interpreter.new_native(name, length, location_member(std::move(callback), shown));
        location_members->put(interpreter.key(name), js::Value::object(function), js::Enumerable);
    };
    location_method("assign", 1, false, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        return set_url_part(interp, "href", js::argument(args, 0));
    });
    location_method("replace", 1, true, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        return set_url_part(interp, "href", js::argument(args, 0), { .in_place = true });
    });
    location_method("reload", 0, false, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        if (!shown_somewhere(internals_of(interp)))
            return js::Value::undefined();
        return navigate_location(interp, internals_of(interp).url, { .reload = true, .in_place = true });
    });
    location_method("toString", 0, false, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return internals_of(interp).string(internals_of(interp).main_world().unshown ? "about:blank" : internals_of(interp).url.serialize());
    });
    location_members->put_accessor(interpreter.key("ancestorOrigins"),
        interpreter.new_native("get ancestorOrigins", 0,
            location_member([](js::Interpreter& interp, js::Value const&, Args) -> Native {
                Realm::Internals& internals = internals_of(interp).main_world();
                if (!shown_somewhere(internals))
                    return string_list(internals_of(interp), {});
                js::Object*& kept = internals_of(interp).same_objects["ancestorOrigins"];
                if (kept == nullptr) {
                    std::vector<std::u16string> origins;
                    for (Realm::Internals::AncestorOrigin const& above : internals.ancestor_origins)
                        origins.emplace_back(above.text.begin(), above.text.end());
                    js::Value const made = string_list(internals_of(interp), std::move(origins));
                    internals_of(interp).same_objects["ancestorOrigins"] = made.as_object();
                    return made;
                }
                return js::Value::object(kept);
            }, false)),
        nullptr, js::Enumerable);
    // valueOf and @@toPrimitive, which every Location is made with.
    std::optional<js::PropertyDescriptor> const value_of = interpreter.intrinsics().object_prototype->get_own_property(interpreter.key("valueOf"));
    location_members->put(interpreter.key("valueOf"), value_of && value_of->value ? *value_of->value : js::Value::undefined(), 0);
    location_members->put(js::PropertyKey::symbol(interpreter.atoms().symbol_to_primitive), js::Value::undefined(), 0);
    in.location = interpreter.heap().allocate<LocationObject>(*location_members, *in.realm_record);
    define_getter(
        in, *global, "location", [](js::Interpreter& interp, js::Value const&, Args) -> Native { return js::Value::object(internals_of(interp).location); },
        [](js::Interpreter& interp, js::Value const&, Args args) -> Native { return set_url_part(interp, "href", js::argument(args, 0)); });

    // History.
    js::Object* history_proto = define_interface(in, "History", nullptr);
    define_getter(in, *history_proto, "length", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        if (!shown_somewhere(internals_of(interp)))
            return no_history(interp);
        return js::Value::number(session_of(internals_of(interp)).length());
    });
    define_getter(in, *history_proto, "state", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        if (!shown_somewhere(internals_of(interp)))
            return no_history(interp);
        Realm::Internals& internals = internals_of(interp);
        Realm::Internals& document_realm = internals.main_world();
        js::Value const state = document_realm.history_state;
        if (state.is_undefined())
            return js::Value::null();
        if (&internals == &document_realm || !state.is_object())
            return state;
        // A script world has a copy of its own, one object for as long as the
        // state is the same.
        if (internals.history_state_copied != state.as_object()) {
            js::Interpreter::Roots const roots(interp);
            interp.root(state);
            std::shared_ptr<SerializedMessage const> const serialized = structured_serialize(document_realm, state, {});
            std::optional<Deserialized> const copy = serialized ? structured_deserialize(internals, *serialized) : std::nullopt;
            if (!copy)
                return std::nullopt;
            internals.history_state = copy->value;
            internals.history_state_copied = state.as_object();
        }
        return internals.history_state;
    });
    define_getter(
        in, *history_proto, "scrollRestoration",
        [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            Realm::Internals& internals = internals_of(interp).main_world();
            if (!shown_somewhere(internals))
                return no_history(interp);
            session_of(internals);
            return internals.string(internals.history_place && internals.history_place->manual_scroll ? "manual" : "auto");
        },
        [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            Realm::Internals& internals = internals_of(interp).main_world();
            std::optional<std::string> const mode = internals.to_utf8(js::argument(args, 0));
            if (!mode)
                return std::nullopt;
            if (*mode != "auto" && *mode != "manual")
                return js::Value::undefined();
            if (!shown_somewhere(internals))
                return no_history(interp);
            session_of(internals);
            if (internals.history_place)
                internals.history_place->manual_scroll = *mode == "manual";
            return js::Value::undefined();
        });
    for (std::string_view const name : { "pushState", "replaceState" }) {
        bool const push = name == "pushState";
        define_operation(interpreter, *history_proto, name, 2, [push](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            if (!shown_somewhere(internals_of(interp)))
                return no_history(interp);
            // (The history is the document's: a script world's call is its page's.)
            Realm::Internals& internals = internals_of(interp).main_world();
            // The state is serialized before anything else (HTML's shared
            // history push/replace state steps), so a state that cannot be
            // cloned throws a DataCloneError; history keeps a clone of it,
            // taken once the URL has been accepted.
            js::Interpreter::Roots const roots(interp);
            std::shared_ptr<SerializedMessage const> const serialized = structured_serialize(internals, js::argument(args, 0), {});
            if (!serialized)
                return std::nullopt;
            std::optional<net::Url> new_url;
            js::Value const url_value = js::argument(args, 2);
            if (!url_value.is_nullish()) {
                std::optional<std::string> const text = internals.to_utf8(url_value);
                if (!text)
                    return std::nullopt;
                std::optional<net::Url> const url = net::parse_url(*text, &internals.base_url());
                if (!url || !may_become(internals.url, *url))
                    return internals.throw_dom_exception("SecurityError", "A history state object with URL '" + *text + "' cannot be created in a document with origin '" + internals.url.serialize_origin() + "'.");
                new_url = *url;
            }
            std::optional<Deserialized> const state = structured_deserialize(internals, *serialized);
            if (!state)
                return std::nullopt;
            internals.history_state = state->value;
            change_history(internals, new_url ? *new_url : internals.url, serialized, push);
            return js::Value::undefined();
        });
    }
    // (The history is the tab's, whichever of its documents asks. A move by
    // nothing is a reload.)
    for (auto const& [name, step] : { std::pair<std::string_view, int> { "back", -1 }, { "forward", 1 }, { "go", 0 } }) {
        define_operation(interpreter, *history_proto, name, 0, [step](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            if (!shown_somewhere(internals_of(interp)))
                return no_history(interp);
            Realm::Internals* top = &internals_of(interp).main_world();
            int delta = step;
            if (step == 0 && !args.empty()) {
                std::optional<double> const given = interp.to_number(args[0]);
                if (!given)
                    return std::nullopt;
                delta = std::isfinite(*given) ? static_cast<int>(std::clamp(*given, -1000.0, 1000.0)) : 0;
            }
            Realm::Internals& own = *top;
            if (delta == 0)
                return own.navigate_from_location(own.url, own, { .script = true, .reload = true, .in_place = true }), js::Value::undefined();
            traverse_history(own, delta);
            return js::Value::undefined();
        });
    }
    global->put(interpreter.key("history"), js::Value::object(interpreter.heap().allocate<PlainPlatformObject>(history_proto, in.realm_record)), js::builtin_attributes);

    // Navigator.
    js::Object* navigator_proto = define_interface(in, "Navigator", nullptr);
    std::string const user_agent = in.hooks.user_agent.empty() ? std::string("Mozilla/5.0 Sashfold/" SASHFOLD_VERSION) : in.hooks.user_agent;
    auto const constant_string = [&](js::Object& target, std::string_view name, std::string value) {
        define_getter(in, target, name, [value](js::Interpreter& interp, js::Value const&, Args) -> Native { return internals_of(interp).string(value); });
    };
    constant_string(*navigator_proto, "userAgent", user_agent);
    // HTML's Gecko compatibility mode, which the user agent string claims:
    // "5.0 (" and the windowing system, and Gecko's productSub.
#if defined(_WIN32)
    constant_string(*navigator_proto, "appVersion", "5.0 (Windows)");
#elif defined(__APPLE__)
    constant_string(*navigator_proto, "appVersion", "5.0 (Macintosh)");
#else
    constant_string(*navigator_proto, "appVersion", "5.0 (X11)");
#endif
    constant_string(*navigator_proto, "appName", "Netscape");
    constant_string(*navigator_proto, "appCodeName", "Mozilla");
    constant_string(*navigator_proto, "product", "Gecko");
    constant_string(*navigator_proto, "productSub", "20100101");
    constant_string(*navigator_proto, "vendor", "");
    constant_string(*navigator_proto, "vendorSub", "");
    constant_string(*navigator_proto, "platform", platform_name());
    constant_string(*navigator_proto, "oscpu", platform_name()); // NavigatorID (HTML §8.9.1.1)
    // The reader's languages (net::languages): the first, and all of them
    // in order, as Accept-Language states them.
    define_getter(in, *navigator_proto, "language", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        std::vector<std::string> const tags = net::languages();
        return internals_of(interp).string(tags.empty() ? std::string("en-US") : tags.front());
    });
    define_getter(in, *navigator_proto, "languages", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        js::Interpreter::Roots const roots(interp);
        js::ArrayObject* languages = interp.new_array();
        interp.root(js::Value::object(languages));
        for (std::string const& tag : net::languages())
            languages->push(internals.string(tag));
        return js::Value::object(languages);
    });
    define_getter(in, *navigator_proto, "onLine", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::boolean(true); });
    define_getter(in, *navigator_proto, "cookieEnabled", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::boolean(true); });
    define_getter(in, *navigator_proto, "webdriver", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::boolean(false); });
    // The PDF viewer opens a PDF a page links to, as in every browser (HTML §8.9.1.6).
    define_getter(in, *navigator_proto, "pdfViewerEnabled", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::boolean(true); });
    define_getter(in, *navigator_proto, "doNotTrack", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::null(); });
    // GPC §3.3: what Sec-GPC tells the server, told the page.
    define_getter(in, *navigator_proto, "globalPrivacyControl", [](js::Interpreter&, js::Value const&, Args) -> Native {
        return js::Value::boolean(net::global_privacy_control());
    });
    define_getter(in, *navigator_proto, "hardwareConcurrency", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(4); });
    define_getter(in, *navigator_proto, "maxTouchPoints", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(0); });
    install_pdf_plugins(in, *navigator_proto);
    install_user_activation(in, *navigator_proto);
    define_operation(interpreter, *navigator_proto, "javaEnabled", 0, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::boolean(false); });
    define_operation(interpreter, *navigator_proto, "sendBeacon", 1, send_beacon);
    define_operation(interpreter, *navigator_proto, "vibrate", 1, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::boolean(false); });
    define_operation(interpreter, *navigator_proto, "registerProtocolHandler", 2, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::undefined(); });
    install_navigator_objects(in, *navigator_proto);
    global->put(interpreter.key("navigator"), js::Value::object(interpreter.heap().allocate<PlainPlatformObject>(navigator_proto, in.realm_record)), js::builtin_attributes);
    global->put(interpreter.key("clientInformation"), *global->get(interpreter, interpreter.key("navigator"), js::Value::object(global)), js::builtin_attributes);

    // Screen.
    js::Object* screen_proto = define_interface(in, "Screen", in.prototype("EventTarget"));
    static constexpr std::string_view screen_event_types[] = { "change" };
    define_event_handlers(in, *screen_proto, screen_event_types);
    for (std::string_view const name : { "width", "availWidth" })
        define_getter(in, *screen_proto, name, [](js::Interpreter& interp, js::Value const&, Args) -> Native { return js::Value::number(static_cast<double>(internals_of(interp).hooks.viewport_width)); });
    for (std::string_view const name : { "height", "availHeight" })
        define_getter(in, *screen_proto, name, [](js::Interpreter& interp, js::Value const&, Args) -> Native { return js::Value::number(static_cast<double>(internals_of(interp).hooks.viewport_height)); });
    for (std::string_view const name : { "colorDepth", "pixelDepth" })
        define_getter(in, *screen_proto, name, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(24); });
    for (std::string_view const name : { "availLeft", "availTop" })
        define_getter(in, *screen_proto, name, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(0); });
    // ScreenOrientation (Screen Orientation §3): the screen's, the same
    // object every time; nothing here locks a screen, so lock() refuses.
    js::Object* orientation_proto = define_interface(in, "ScreenOrientation", in.prototype("EventTarget"));
    define_getter(in, *orientation_proto, "type", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        bool const landscape = internals.hooks.viewport_width >= internals.hooks.viewport_height;
        return internals.string(landscape ? "landscape-primary" : "portrait-primary");
    });
    define_getter(in, *orientation_proto, "angle", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(0); });
    define_promise_operation(interpreter, *orientation_proto, "lock", 1, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return rejected_promise(interp, dom_exception_value(internals_of(interp), "NotSupportedError", "screen.orientation.lock() is not available on this device."));
    });
    define_operation(interpreter, *orientation_proto, "unlock", 0, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::undefined(); });
    static constexpr std::string_view orientation_event_types[] = { "change" };
    define_event_handlers(in, *orientation_proto, orientation_event_types);
    define_getter(in, *screen_proto, "orientation", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        return js::Value::object(same_object(internals, "screen.orientation", [&] {
            return internals.interpreter.heap().allocate<EventTargetObject>(internals.prototype("ScreenOrientation"));
        }));
    });
    global->put(interpreter.key("screen"), js::Value::object(interpreter.heap().allocate<EventTargetObject>(screen_proto)), js::builtin_attributes);

    // Storage.
    js::Object* storage_proto = define_interface(in, "Storage", nullptr);
    auto const this_storage = [](js::Interpreter& interp, js::Value const& this_value) -> std::optional<StorageObject*> {
        if (this_value.is_object()) {
            if (auto* storage = dynamic_cast<StorageObject*>(this_value.as_object()))
                return storage;
        }
        return interp.throw_type_error("Illegal invocation");
    };
    define_getter(in, *storage_proto, "length", [this_storage](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<StorageObject*> const storage = this_storage(interp, this_value);
        if (!storage)
            return std::nullopt;
        return js::Value::number(static_cast<double>((*storage)->length()));
    });
    define_operation(interpreter, *storage_proto, "key", 1, [this_storage](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<StorageObject*> const storage = this_storage(interp, this_value);
        if (!storage)
            return std::nullopt;
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        std::optional<std::string> const name
            = *index >= 0 && *index < 4294967296.0 ? (*storage)->key_at(static_cast<std::size_t>(*index)) : std::nullopt;
        if (!name)
            return js::Value::null();
        return internals_of(interp).string(*name);
    });
    define_operation(interpreter, *storage_proto, "getItem", 1, [this_storage](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<StorageObject*> const storage = this_storage(interp, this_value);
        if (!storage)
            return std::nullopt;
        std::optional<std::string> const key = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!key)
            return std::nullopt;
        std::optional<std::string> const value = (*storage)->find(*key);
        return value ? internals_of(interp).string(*value) : js::Value::null();
    });
    define_operation(interpreter, *storage_proto, "setItem", 2, [this_storage](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<StorageObject*> const storage = this_storage(interp, this_value);
        if (!storage)
            return std::nullopt;
        std::optional<std::string> key = internals_of(interp).to_utf8(js::argument(args, 0));
        std::optional<std::string> value = internals_of(interp).to_utf8(js::argument(args, 1));
        if (!key || !value)
            return std::nullopt;
        (*storage)->put_item(std::move(*key), std::move(*value));
        return js::Value::undefined();
    });
    define_operation(interpreter, *storage_proto, "removeItem", 1, [this_storage](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<StorageObject*> const storage = this_storage(interp, this_value);
        if (!storage)
            return std::nullopt;
        std::optional<std::string> const key = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!key)
            return std::nullopt;
        (*storage)->remove_item(*key);
        return js::Value::undefined();
    });
    define_operation(interpreter, *storage_proto, "clear", 0, [this_storage](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<StorageObject*> const storage = this_storage(interp, this_value);
        if (!storage)
            return std::nullopt;
        (*storage)->clear_items();
        return js::Value::undefined();
    });
    // localStorage is the host's area for the origin when it keeps one —
    // a page at an opaque origin (data:, about:) has none to share — and
    // sessionStorage the tab's for the origin, else the document's own.
    StorageArea* local_area = nullptr;
    StorageArea* session_area = nullptr;
    {
        // Local files share one area, as the browsers give them.
        std::string const origin = in.url.scheme == "file" ? std::string("file://") : in.url.serialize_origin();
        if (origin != "null" && in.hooks.local_storage)
            local_area = in.hooks.local_storage(origin);
        if (origin != "null" && in.hooks.session_storage)
            session_area = in.hooks.session_storage(origin);
    }
    // A document sandboxed into an opaque origin has neither: reading one is a
    // SecurityError, as there is no storage key for such an origin.
    in.local_storage_object = interpreter.heap().allocate<StorageObject>(storage_proto, in.realm_record, local_area);
    in.session_storage_object = interpreter.heap().allocate<StorageObject>(storage_proto, in.realm_record, session_area);
    define_getter(in, *global, "localStorage", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        if (internals.sandbox_flags & sandboxing::origin)
            return internals.throw_dom_exception("SecurityError", "The document is sandboxed and lacks the 'allow-same-origin' flag.");
        return js::Value::object(internals.local_storage_object);
    });
    define_getter(in, *global, "sessionStorage", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        if (internals.sandbox_flags & sandboxing::origin)
            return internals.throw_dom_exception("SecurityError", "The document is sandboxed and lacks the 'allow-same-origin' flag.");
        return js::Value::object(internals.session_storage_object);
    });

    // Performance.
    // Performance (High Resolution Time, Performance Timeline), an
    // EventTarget, with the PerformanceTiming, PerformanceNavigation and
    // EventCounts it hands out — each the same object every time. Nothing
    // records entries yet: the lists are empty and the counts zero.
    js::Object* performance_proto = define_interface(in, "Performance", in.prototype("EventTarget"));
    define_operation(interpreter, *performance_proto, "now", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        return js::Value::number(internals.now() - internals.time_origin);
    });
    define_getter(in, *performance_proto, "timeOrigin", [](js::Interpreter& interp, js::Value const&, Args) -> Native { return js::Value::number(internals_of(interp).time_origin); });
    for (std::string_view const name : { "clearResourceTimings", "setResourceTimingBufferSize" })
        define_operation(interpreter, *performance_proto, name, 0, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::undefined(); });
    // The timeline (marks, measures, the navigation entry, the observers) is
    // a group of its own (Performance.cpp).
    define_operation(interpreter, *performance_proto, "toJSON", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native { return js::Value::object(interp.new_object()); });
    static constexpr std::string_view performance_event_types[] = { "resourcetimingbufferfull" };
    define_event_handlers(in, *performance_proto, performance_event_types);
    js::Object* timing_proto = define_interface(in, "PerformanceTiming", nullptr);
    for (std::string_view const name : { "navigationStart", "fetchStart", "domainLookupStart", "domainLookupEnd", "connectStart", "connectEnd",
             "requestStart", "responseStart", "responseEnd", "domLoading" })
        define_getter(in, *timing_proto, name, [](js::Interpreter& interp, js::Value const&, Args) -> Native { return js::Value::number(internals_of(interp).time_origin); });
    for (std::string_view const name : { "unloadEventStart", "unloadEventEnd", "redirectStart", "redirectEnd", "secureConnectionStart" })
        define_getter(in, *timing_proto, name, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(0); });
    // The document's milestones as times since the epoch, 0 until reached.
    for (std::size_t i = 0; i < std::size(document_milestones); ++i)
        define_plain_attribute(interpreter, *timing_proto, document_milestones[i], legacy_milestone, nullptr, MemberKind::Plain, static_cast<std::uint32_t>(i));
    define_operation(interpreter, *timing_proto, "toJSON", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native { return js::Value::object(interp.new_object()); });
    js::Object* navigation_proto = define_interface(in, "PerformanceNavigation", nullptr);
    define_getter(in, *navigation_proto, "type", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(0); });
    define_getter(in, *navigation_proto, "redirectCount", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(0); });
    define_operation(interpreter, *navigation_proto, "toJSON", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native { return js::Value::object(interp.new_object()); });
    {
        std::optional<js::Value> const constructor = navigation_proto->get(interpreter, interpreter.key("constructor"), js::Value::object(navigation_proto));
        for (auto const& [name, value] : { std::pair { "TYPE_NAVIGATE", 0.0 }, std::pair { "TYPE_RELOAD", 1.0 }, std::pair { "TYPE_BACK_FORWARD", 2.0 },
                 std::pair { "TYPE_RESERVED", 255.0 } }) {
            navigation_proto->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
            if (constructor && constructor->is_object())
                constructor->as_object()->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
        }
    }
    js::Object* event_counts_proto = define_interface(in, "EventCounts", nullptr);
    define_getter(in, *event_counts_proto, "size", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::number(0); });
    define_operation(interpreter, *event_counts_proto, "get", 1, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::undefined(); });
    define_operation(interpreter, *event_counts_proto, "has", 1, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::boolean(false); });
    define_operation(interpreter, *event_counts_proto, "forEach", 1, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::undefined(); });
    for (std::string_view const name : { "entries", "keys", "values" })
        define_operation(interpreter, *event_counts_proto, name, 0, empty_iterator);
    if (std::optional<js::Value> const entries = event_counts_proto->get(interpreter, interpreter.key("entries"), js::Value::object(event_counts_proto)))
        event_counts_proto->put(js::PropertyKey::symbol(interpreter.atoms().symbol_iterator), *entries, js::Writable | js::Configurable);
    for (auto const& [name, interface] : { std::pair { "timing", "PerformanceTiming" }, std::pair { "navigation", "PerformanceNavigation" },
             std::pair { "eventCounts", "EventCounts" } }) {
        define_getter(in, *performance_proto, name,
            [key = std::string(name), interface_name = std::string(interface)](js::Interpreter& interp, js::Value const&, Args) -> Native {
                Realm::Internals& internals = internals_of(interp);
                return js::Value::object(same_object(internals, "performance." + key, [&] {
                    return internals.interpreter.heap().allocate<PlainPlatformObject>(internals.prototype(interface_name), internals.realm_record);
                }));
            });
    }
    global->put(interpreter.key("performance"), js::Value::object(interpreter.heap().allocate<EventTargetObject>(performance_proto)), js::builtin_attributes);

    // Observers. IntersectionObserver and ResizeObserver are their own
    // machinery (Intersection.cpp, ResizeObserver.cpp), installed with the
    // element machinery.
    // MutationObserver is its own machinery (Mutations.cpp): it watches the
    // tree for real, so it is not one of the stand-ins above.
    // customElements is installed with the rest of its machinery
    // (CustomElements.cpp), after the element interfaces it builds on.

    // Crypto (Web Crypto §10): randomUUID and getRandomValues over an
    // array-like, and subtle, the same SubtleCrypto object every time.
    js::Object* crypto = define_interface(in, "Crypto", nullptr);
    // crypto.subtle (Web Crypto §14): its operations and CryptoKey are
    // WebCrypto.cpp's.
    js::Object* subtle = define_interface(in, "SubtleCrypto", nullptr);
    define_getter(in, *crypto, "subtle", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        return js::Value::object(same_object(internals, "crypto.subtle", [&] {
            return internals.interpreter.heap().allocate<PlainPlatformObject>(internals.prototype("SubtleCrypto"), internals.realm_record);
        }));
    });
    global->put(interpreter.key("crypto"), js::Value::object(interpreter.heap().allocate<PlainPlatformObject>(crypto, in.realm_record)), js::builtin_attributes);
    install_web_crypto(in, *subtle);
    define_operation(interpreter, *crypto, "randomUUID", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return internals_of(interp).string(random_uuid());
    });
    define_operation(interpreter, *crypto, "getRandomValues", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        // Web Crypto §10.1.1: an integer typed array of at most 65536
        // bytes, filled in place; a float view or a DataView is a
        // TypeMismatchError.
        js::Value const array = js::argument(args, 0);
        if (!array.is_object() || (array.as_object()->class_id() != js::Object::Class::TypedArray && array.as_object()->class_id() != js::Object::Class::DataView))
            return interp.throw_type_error("Failed to execute 'getRandomValues' on 'Crypto': parameter 1 is not of type 'ArrayBufferView'.");
        Realm::Internals& internals = internals_of(interp);
        if (array.as_object()->class_id() == js::Object::Class::DataView)
            return internals.throw_dom_exception("TypeMismatchError", "The provided ArrayBufferView is of type 'DataView', which is not an integer array type.");
        auto& typed = *static_cast<js::TypedArrayObject*>(array.as_object());
        switch (typed.element_type()) {
        case js::ElementType::Float16:
        case js::ElementType::Float32:
        case js::ElementType::Float64:
            return internals.throw_dom_exception("TypeMismatchError", "The provided ArrayBufferView is of type '" + std::string(js::element_type_name(typed.element_type())) + "', which is not an integer array type.");
        case js::ElementType::Int8:
        case js::ElementType::Uint8:
        case js::ElementType::Uint8Clamped:
        case js::ElementType::Int16:
        case js::ElementType::Uint16:
        case js::ElementType::Int32:
        case js::ElementType::Uint32:
        case js::ElementType::BigInt64:
        case js::ElementType::BigUint64:
            break;
        }
        std::size_t const byte_length = typed.byte_length();
        if (byte_length > 65536)
            return internals.throw_dom_exception("QuotaExceededError", "The ArrayBufferView's byte length (" + std::to_string(byte_length) + ") exceeds the number of bytes of entropy available via this API (65536).");
        std::random_device device;
        std::uint8_t* bytes = typed.buffer()->data() + typed.byte_offset();
        for (std::size_t i = 0; i < byte_length; i += 4) {
            std::uint32_t const word = device();
            for (std::size_t k = 0; k < 4 && i + k < byte_length; ++k)
                bytes[i + k] = static_cast<std::uint8_t>(word >> (8 * k));
        }
        return array;
    });

    // DOMException.
    js::Object* dom_exception = define_interface(in, "DOMException", interpreter.intrinsics().error_prototype,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> const message = js::argument(args, 0).is_undefined() ? std::optional<std::string>("") : internals.to_utf8(args[0]);
            std::optional<std::string> const name = js::argument(args, 1).is_undefined() ? std::optional<std::string>("Error") : internals.to_utf8(args[1]);
            if (!message || !name)
                return std::nullopt;
            // Built without being thrown: a page probing `new DOMException`
            // raises nothing, and the throw count must not say it did.
            return dom_exception_value(internals, *name, *message);
        },
        0);
    for (auto const& [name, code] : { std::pair { "INDEX_SIZE_ERR", 1 }, std::pair { "DOMSTRING_SIZE_ERR", 2 }, std::pair { "HIERARCHY_REQUEST_ERR", 3 }, std::pair { "WRONG_DOCUMENT_ERR", 4 },
             std::pair { "INVALID_CHARACTER_ERR", 5 }, std::pair { "NO_MODIFICATION_ALLOWED_ERR", 7 }, std::pair { "NOT_FOUND_ERR", 8 },
             std::pair { "NOT_SUPPORTED_ERR", 9 }, std::pair { "INUSE_ATTRIBUTE_ERR", 10 }, std::pair { "INVALID_STATE_ERR", 11 }, std::pair { "SYNTAX_ERR", 12 },
             std::pair { "INVALID_MODIFICATION_ERR", 13 }, std::pair { "NAMESPACE_ERR", 14 }, std::pair { "INVALID_ACCESS_ERR", 15 }, std::pair { "VALIDATION_ERR", 16 },
             std::pair { "TYPE_MISMATCH_ERR", 17 }, std::pair { "SECURITY_ERR", 18 }, std::pair { "NETWORK_ERR", 19 }, std::pair { "ABORT_ERR", 20 },
             std::pair { "URL_MISMATCH_ERR", 21 }, std::pair { "QUOTA_EXCEEDED_ERR", 22 }, std::pair { "TIMEOUT_ERR", 23 },
             std::pair { "INVALID_NODE_TYPE_ERR", 24 }, std::pair { "DATA_CLONE_ERR", 25 } }) {
        dom_exception->put(interpreter.key(name), js::Value::number(code), js::Enumerable);
        std::optional<js::Value> const constructor = dom_exception->get(interpreter, interpreter.key("constructor"), js::Value::object(dom_exception));
        if (constructor && constructor->is_object())
            constructor->as_object()->put(interpreter.key(name), js::Value::number(code), js::Enumerable);
    }

    // URL and URLSearchParams.
    js::Object* url_proto = define_interface(in, "URL", nullptr,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            std::optional<net::Url> base;
            js::Value const base_value = js::argument(args, 1);
            if (!base_value.is_undefined()) {
                std::optional<std::string> const base_text = internals.to_utf8(base_value);
                if (!base_text)
                    return std::nullopt;
                base = net::parse_url(*base_text);
                if (!base)
                    return interp.throw_type_error("Failed to construct 'URL': Invalid base URL");
            }
            std::optional<net::Url> url = net::parse_url(*text, base ? &*base : nullptr);
            if (!url)
                return interp.throw_type_error("Failed to construct 'URL': Invalid URL");
            return js::Value::object(interp.heap().allocate<UrlObject>(internals.prototype("URL"), std::move(*url)));
        },
        1);
    for (std::string_view const part : { "href", "protocol", "host", "hostname", "port", "pathname", "search", "hash", "origin", "username", "password" }) {
        std::string const part_name(part);
        js::NativeFunction::Callback const getter = [part_name](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<UrlObject*> const url = this_url(interp, this_value);
            if (!url)
                return std::nullopt;
            // (A URL's own origin is the standard's, whatever a document
            // at that address would have: an extension's scheme has none.
            // To an extension's own scripts it has one, as in both
            // browsers: they compare a sender's origin with their own.)
            if (part_name == "origin")
                return internals_of(interp).string(url_origin_text(internals_of(interp), (*url)->url));
            return internals_of(interp).string(url_part((*url)->url, part_name));
        };
        if (part == "origin") { // read-only (URL §6.4)
            define_getter(in, *url_proto, part, getter);
            continue;
        }
        define_getter(
            in, *url_proto, part, getter,
            [part_name](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<UrlObject*> const url = this_url(interp, this_value);
                if (!url)
                    return std::nullopt;
                Realm::Internals& internals = internals_of(interp);
                std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
                if (!text)
                    return std::nullopt;
                net::Url& target = (*url)->url;
                if (!apply_url_part(target, part_name, *text))
                    return interp.throw_type_error("Failed to set the 'href' property on 'URL': Invalid URL");
                if (part_name == "search" && (*url)->search_params)
                    static_cast<SearchParamsObject*>((*url)->search_params)->pairs = parse_query(target.query.value_or(""));
                return js::Value::undefined();
            });
    }
    define_operation(interpreter, *url_proto, "toString", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<UrlObject*> const url = this_url(interp, this_value);
        if (!url)
            return std::nullopt;
        return internals_of(interp).string((*url)->url.serialize());
    });
    define_operation(interpreter, *url_proto, "toJSON", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<UrlObject*> const url = this_url(interp, this_value);
        if (!url)
            return std::nullopt;
        return internals_of(interp).string((*url)->url.serialize());
    });
    define_getter(in, *url_proto, "searchParams", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<UrlObject*> const url = this_url(interp, this_value);
        if (!url)
            return std::nullopt;
        if (!(*url)->search_params) {
            auto* params = interp.heap().allocate<SearchParamsObject>(internals_of(interp).prototype("URLSearchParams"));
            params->owner = *url;
            params->pairs = parse_query((*url)->url.query.value_or(""));
            (*url)->search_params = params;
        }
        return js::Value::object((*url)->search_params);
    });
    {
        std::optional<js::Value> const constructor = url_proto->get(interpreter, interpreter.key("constructor"), js::Value::object(url_proto));
        if (constructor && constructor->is_object()) {
            js::Object& url_constructor = *constructor->as_object();
            define_operation(interpreter, url_constructor, "canParse", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
                Realm::Internals& internals = internals_of(interp);
                std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
                if (!text)
                    return std::nullopt;
                std::optional<net::Url> base;
                if (!js::argument(args, 1).is_undefined()) {
                    std::optional<std::string> const base_text = internals.to_utf8(args[1]);
                    if (!base_text)
                        return std::nullopt;
                    base = net::parse_url(*base_text);
                    if (!base)
                        return js::Value::boolean(false);
                }
                return js::Value::boolean(net::parse_url(*text, base ? &*base : nullptr).has_value());
            });
            // URL.parse: what the constructor makes, or null where it throws.
            define_operation(interpreter, url_constructor, "parse", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
                Realm::Internals& internals = internals_of(interp);
                std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
                if (!text)
                    return std::nullopt;
                std::optional<net::Url> base;
                if (!js::argument(args, 1).is_undefined()) {
                    std::optional<std::string> const base_text = internals.to_utf8(args[1]);
                    if (!base_text)
                        return std::nullopt;
                    base = net::parse_url(*base_text);
                    if (!base)
                        return js::Value::null();
                }
                std::optional<net::Url> url = net::parse_url(*text, base ? &*base : nullptr);
                if (!url)
                    return js::Value::null();
                return js::Value::object(interp.heap().allocate<UrlObject>(internals.prototype("URL"), std::move(*url)));
            });
            // URL.createObjectURL (File API §8.3): a new blob: URL, the
            // serialized origin of the document asking and a random UUID, put
            // in the blob URL store for the Blob given.
            define_operation(interpreter, url_constructor, "createObjectURL", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
                Realm::Internals& internals = internals_of(interp);
                js::Value const given = js::argument(args, 0);
                // A MediaSource is named the same way (MSE §3.4), kept by the realm
                // until the URL is revoked.
                if (std::string named = "blob:" + internals.origin_url.serialize_origin() + "/" + random_uuid();
                    register_media_source_url(internals, given, named))
                    return internals.string(named);
                auto const* const blob = given.is_object() ? dynamic_cast<BlobObject const*>(given.as_object()) : nullptr;
                if (!blob)
                    return interp.throw_type_error("Failed to execute 'createObjectURL' on 'URL': parameter 1 is not of type 'Blob'.");
                std::string made = "blob:" + internals.origin_url.serialize_origin() + "/" + random_uuid();
                internals.agent.blob_urls.add(made, { blob->bytes(), blob->type, internals.origin_url, document_origin(internals).opaque_id },
                    internals.document);
                return internals.string(made);
            });
            // URL.revokeObjectURL (File API §8.3): the URL's entry leaves the
            // store, when a document of the origin that made it asks.
            define_operation(interpreter, url_constructor, "revokeObjectURL", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
                Realm::Internals& internals = internals_of(interp);
                std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
                if (!text)
                    return std::nullopt;
                std::optional<net::Url> const url = net::parse_url(*text);
                if (!url || url->scheme != "blob")
                    return js::Value::undefined();
                internals.media_source_urls.erase(url->serialize(true));
                BlobUrls::revoke(url->serialize(true), internals.origin_url, document_origin(internals).opaque_id);
                return js::Value::undefined();
            });
        }
    }
    js::Object* params_proto = define_interface(in, "URLSearchParams", nullptr,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            auto* params = interp.heap().allocate<SearchParamsObject>(internals.prototype("URLSearchParams"));
            js::Interpreter::Roots const roots(interp);
            interp.root(js::Value::object(params));
            js::Value const init = js::argument(args, 0);
            if (init.is_undefined())
                return js::Value::object(params);
            if (init.is_object()) {
                if (auto* other = dynamic_cast<SearchParamsObject*>(init.as_object())) {
                    params->pairs = other->pairs;
                    return js::Value::object(params);
                }
                // WebIDL's union: an object with an iterator is a sequence of
                // pairs (an array, a Map, any iterable), each pair iterated in
                // turn; any other object is a record of its own keys.
                std::optional<js::Value> const iterator_method
                    = interp.get(init, js::PropertyKey::symbol(interp.atoms().symbol_iterator));
                if (!iterator_method)
                    return std::nullopt;
                if (!iterator_method->is_undefined() && !iterator_method->is_null()) {
                    std::optional<std::vector<js::Value>> const entries = interp.iterable_to_list(init);
                    if (!entries)
                        return std::nullopt;
                    for (js::Value const& entry : *entries)
                        interp.root(entry);
                    for (js::Value const& entry : *entries) {
                        if (!entry.is_object())
                            return interp.throw_type_error("Failed to construct 'URLSearchParams': The provided value cannot be converted to a sequence.");
                        std::optional<std::vector<js::Value>> const pair = interp.iterable_to_list(entry);
                        if (!pair)
                            return std::nullopt;
                        if (pair->size() != 2)
                            return interp.throw_type_error("Failed to construct 'URLSearchParams': Sequence initializer must only contain pair elements");
                        std::optional<std::string> const name = internals.to_utf8((*pair)[0]);
                        std::optional<std::string> const value = internals.to_utf8((*pair)[1]);
                        if (!name || !value)
                            return std::nullopt;
                        params->pairs.emplace_back(*name, *value);
                    }
                    return js::Value::object(params);
                }
                for (js::PropertyKey const& key : init.as_object()->own_keys()) {
                    if (!key.is_string())
                        continue;
                    std::optional<js::PropertyDescriptor> const descriptor = init.as_object()->get_own_property(key);
                    if (!descriptor || !descriptor->enumerable.value_or(false))
                        continue;
                    std::optional<js::Value> const value = interp.get(init, key);
                    if (!value)
                        return std::nullopt;
                    std::optional<std::string> const text = internals.to_utf8(*value);
                    if (!text)
                        return std::nullopt;
                    params->pairs.emplace_back(key.is_index() ? std::to_string(key.as_index()) : key.as_atom()->to_utf8(), *text);
                }
                return js::Value::object(params);
            }
            std::optional<std::string> const text = internals.to_utf8(init);
            if (!text)
                return std::nullopt;
            params->pairs = parse_query(*text);
            return js::Value::object(params);
        },
        0);
    define_operation(interpreter, *params_proto, "append", 2, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SearchParamsObject*> const params = this_params(interp, this_value);
        if (!params)
            return std::nullopt;
        std::optional<std::string> const name = internals_of(interp).to_utf8(js::argument(args, 0));
        std::optional<std::string> const value = internals_of(interp).to_utf8(js::argument(args, 1));
        if (!name || !value)
            return std::nullopt;
        (*params)->pairs.emplace_back(*name, *value);
        update_owner(**params);
        return js::Value::undefined();
    });
    define_operation(interpreter, *params_proto, "delete", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SearchParamsObject*> const params = this_params(interp, this_value);
        if (!params)
            return std::nullopt;
        std::optional<std::string> const name = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        auto& pairs = (*params)->pairs;
        pairs.erase(std::remove_if(pairs.begin(), pairs.end(), [&](auto const& pair) { return pair.first == *name; }), pairs.end());
        update_owner(**params);
        return js::Value::undefined();
    });
    define_operation(interpreter, *params_proto, "get", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SearchParamsObject*> const params = this_params(interp, this_value);
        if (!params)
            return std::nullopt;
        std::optional<std::string> const name = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        for (auto const& [key, value] : (*params)->pairs) {
            if (key == *name)
                return internals_of(interp).string(value);
        }
        return js::Value::null();
    });
    define_operation(interpreter, *params_proto, "getAll", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SearchParamsObject*> const params = this_params(interp, this_value);
        if (!params)
            return std::nullopt;
        std::optional<std::string> const name = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        js::Interpreter::Roots const roots(interp);
        js::ArrayObject* values = interp.new_array();
        interp.root(js::Value::object(values));
        for (auto const& [key, value] : (*params)->pairs) {
            if (key == *name)
                values->push(internals_of(interp).string(value));
        }
        return js::Value::object(values);
    });
    define_operation(interpreter, *params_proto, "has", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SearchParamsObject*> const params = this_params(interp, this_value);
        if (!params)
            return std::nullopt;
        std::optional<std::string> const name = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        for (auto const& [key, value] : (*params)->pairs) {
            if (key == *name)
                return js::Value::boolean(true);
        }
        return js::Value::boolean(false);
    });
    define_operation(interpreter, *params_proto, "set", 2, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SearchParamsObject*> const params = this_params(interp, this_value);
        if (!params)
            return std::nullopt;
        std::optional<std::string> const name = internals_of(interp).to_utf8(js::argument(args, 0));
        std::optional<std::string> const value = internals_of(interp).to_utf8(js::argument(args, 1));
        if (!name || !value)
            return std::nullopt;
        auto& pairs = (*params)->pairs;
        bool replaced = false;
        for (auto it = pairs.begin(); it != pairs.end();) {
            if (it->first != *name) {
                ++it;
            } else if (!replaced) {
                it->second = *value;
                replaced = true;
                ++it;
            } else {
                it = pairs.erase(it);
            }
        }
        if (!replaced)
            pairs.emplace_back(*name, *value);
        update_owner(**params);
        return js::Value::undefined();
    });
    define_operation(interpreter, *params_proto, "sort", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SearchParamsObject*> const params = this_params(interp, this_value);
        if (!params)
            return std::nullopt;
        std::stable_sort((*params)->pairs.begin(), (*params)->pairs.end(), [](auto const& a, auto const& b) {
            return js::utf16_from_utf8(a.first) < js::utf16_from_utf8(b.first);
        });
        update_owner(**params);
        return js::Value::undefined();
    });
    define_operation(interpreter, *params_proto, "toString", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SearchParamsObject*> const params = this_params(interp, this_value);
        if (!params)
            return std::nullopt;
        return internals_of(interp).string(serialize_query((*params)->pairs));
    });
    define_getter(in, *params_proto, "size", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SearchParamsObject*> const params = this_params(interp, this_value);
        if (!params)
            return std::nullopt;
        return js::Value::number(static_cast<double>((*params)->pairs.size()));
    });
    define_operation(interpreter, *params_proto, "forEach", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SearchParamsObject*> const params = this_params(interp, this_value);
        if (!params)
            return std::nullopt;
        js::Value const callback = js::argument(args, 0);
        if (!js::Interpreter::is_callable(callback))
            return interp.throw_type_error("parameter 1 is not of type 'Function'");
        std::vector<std::pair<std::string, std::string>> const pairs = (*params)->pairs;
        Realm::Internals& internals = internals_of(interp);
        js::Interpreter::Roots const roots(interp);
        interp.root(this_value);
        interp.root(callback);
        js::Value const this_argument = js::argument(args, 1);
        interp.root(this_argument);
        for (auto const& [name, value] : pairs) {
            // The value's string is held before the name's is made: making
            // the second may collect, and swept the first.
            js::Interpreter::Roots const pair_roots(interp);
            js::Value const arguments[3] = { interp.root(internals.string(value)), interp.root(internals.string(name)), this_value };
            if (!interp.call(callback, this_argument, arguments))
                return std::nullopt;
        }
        return js::Value::undefined();
    });
    for (std::string_view const name : { "keys", "values", "entries" }) {
        bool const pairs_out = name == "entries";
        bool const keys = name == "keys";
        define_operation(interpreter, *params_proto, name, 0, [pairs_out, keys](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SearchParamsObject*> const params = this_params(interp, this_value);
            if (!params)
                return std::nullopt;
            js::Interpreter::Roots const roots(interp);
            js::ArrayObject* out = interp.new_array();
            interp.root(js::Value::object(out));
            for (auto const& [key, value] : (*params)->pairs) {
                if (keys) {
                    out->push(internals_of(interp).string(key));
                } else if (pairs_out) {
                    js::Value const pair[2] = { internals_of(interp).string(key), js::Value::undefined() };
                    interp.root(pair[0]);
                    js::ArrayObject* entry = interp.new_array(pair);
                    entry->set_element(1, internals_of(interp).string(value));
                    out->push(js::Value::object(entry));
                } else {
                    out->push(internals_of(interp).string(value));
                }
            }
            // An iterator over them, as the iterable declaration gives (over
            // the list as it is now, not a live one).
            std::optional<js::Value> const make
                = interp.get(js::Value::object(out), js::PropertyKey::symbol(interp.atoms().symbol_iterator));
            if (!make)
                return std::nullopt;
            return interp.call(*make, js::Value::object(out), {});
        });
    }
    // WebIDL §3.7.10: @@iterator is the entries function itself.
    if (std::optional<js::Value> const entries = params_proto->get(interpreter, interpreter.key("entries"), js::Value::object(params_proto)))
        params_proto->put(js::PropertyKey::symbol(interpreter.atoms().symbol_iterator), *entries, js::Writable | js::Configurable);

    // The window's event handlers: HTML's GlobalEventHandlers, its
    // WindowEventHandlers, and the device, gamepad and install sets the
    // other specifications put on the window alone.
    define_event_handlers(in, *global, global_event_handler_types());
    define_event_handlers(in, *global, window_event_handler_types());
    static constexpr std::string_view window_only_event_types[] = { "appinstalled", "beforeinstallprompt", "devicemotion",
        "deviceorientation", "deviceorientationabsolute", "gamepadconnected", "gamepaddisconnected", "search" };
    define_event_handlers(in, *global, window_only_event_types);

    // The window's bars (HTML §7.2.2.2): a browser's location bar, menu bar
    // and the rest, each visible, as a page with a browser around it sees
    // them. And window.external (HTML §16.1.3), whose methods do nothing.
    js::Object* const bar_proto = define_interface(in, "BarProp", nullptr);
    define_getter(in, *bar_proto, "visible", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::boolean(true); });
    for (std::string_view const bar : { "locationbar", "menubar", "personalbar", "scrollbars", "statusbar", "toolbar" })
        global->put(interpreter.key(bar), js::Value::object(interpreter.new_object(bar_proto)), js::builtin_attributes);
    js::Object* const external_proto = define_interface(in, "External", nullptr);
    for (std::string_view const method : { "AddSearchProvider", "IsSearchProviderInstalled" })
        define_operation(interpreter, *external_proto, method, 0, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::undefined(); });
    global->put(interpreter.key("external"), js::Value::object(interpreter.new_object(external_proto)), js::builtin_attributes);
}

namespace {

// A page's frames measure by the scale their page is shown at.
void set_device_scale(Realm::Internals& in, float scale)
{
    in.hooks.device_scale = scale;
    for (ChildFrame& frame : in.child_frames) {
        if (frame.realm)
            set_device_scale(frame.realm->internals(), scale);
    }
}

}

void Realm::viewport_changed(float width, float height, float device_scale)
{
    Internals& in = *m_internals;
    bool const rescaled = device_scale > 0 && in.hooks.device_scale != device_scale;
    if (in.ended || (in.hooks.viewport_width == width && in.hooks.viewport_height == height && !rescaled))
        return;
    in.hooks.viewport_width = width;
    in.hooks.viewport_height = height;
    if (rescaled)
        set_device_scale(in, device_scale);
    in.post_task([&in] {
        in.realm.dispatch_event(nullptr, "resize");
        evaluate_media_queries(in);
    });
}

void Realm::preferences_changed()
{
    Internals& in = *m_internals;
    if (in.ended)
        return;
    in.post_task([&in] { evaluate_media_queries(in); });
    for (ChildFrame& frame : in.child_frames) {
        if (frame.realm)
            frame.realm->preferences_changed();
    }
}

}
