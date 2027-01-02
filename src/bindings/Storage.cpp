#include "bindings/Internal.h"
#include "net/PublicSuffix.h"

// localStorage and sessionStorage (HTML §12.2): an area of strings for an
// origin, the host's when it keeps one, and the storage events that tell
// every other document over the same area of each change.

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <utility>

namespace sashfold::bindings {

// A document's place among those that hear of changes. The documents of
// other tabs may be on threads of their own: the areas are compared, and
// everything else is for the document's own thread.
struct StorageListener {
    std::atomic<StorageArea*> local { nullptr };
    std::atomic<StorageArea*> session { nullptr };
    std::shared_ptr<Agent::RemoteTasks> remote;
    std::weak_ptr<bool> alive;
    Realm::Internals* internals = nullptr;
};

namespace {

struct Listeners {
    std::mutex mutex;
    std::vector<std::shared_ptr<StorageListener>> open;
};

Listeners& listeners()
{
    // Never destroyed: a page's thread may outlast the statics' end.
    static auto* const list = new Listeners;
    return *list;
}

}

std::mutex& storage_areas_mutex()
{
    static std::mutex mutex;
    return mutex;
}

namespace {

// What a site may keep in one area, in UTF-16 code units of names and values
// together: what the other browsers let it.
constexpr std::size_t most_kept = 5u * 1024u * 1024u;

std::size_t utf16_length(std::string_view text)
{
    std::size_t units = 0;
    for (char const c : text) {
        auto const byte = static_cast<unsigned char>(c);
        units += (byte & 0xC0) == 0x80 ? 0u : byte >= 0xF0 ? 2u : 1u;
    }
    return units;
}

// Whether the area has room for `value` under `key`, in the place of `old`
// when there is one. One that holds too much already may still shrink.
bool has_room(StorageArea const& area, std::string_view key, std::string_view value, std::string const* old)
{
    if (old != nullptr && value.size() <= old->size())
        return true;
    std::size_t bytes = key.size() + value.size();
    for (auto const& [name, kept] : area.items)
        bytes += name.size() + kept.size();
    if (bytes <= most_kept)
        return true; // no text has more code units than bytes
    std::size_t units = utf16_length(value) + (old == nullptr ? utf16_length(key) : 0);
    for (auto const& [name, kept] : area.items)
        units += utf16_length(name) + (&kept == old ? 0 : utf16_length(kept));
    return units <= most_kept;
}

Native no_room(js::Interpreter& interp, std::string const& key)
{
    return internals_of(interp).throw_dom_exception("QuotaExceededError", "Failed to execute 'setItem' on 'Storage': Setting the value of '" + key + "' exceeded the quota.");
}

}

StorageChange change_storage(StorageArea& area, std::optional<std::string> const& key, std::optional<std::string> const& value,
    std::optional<std::string>& old, bool limited)
{
    old.reset();
    if (!key) {
        if (area.items.empty())
            return StorageChange::None;
        area.items.clear();
        ++area.changes;
        return StorageChange::Made;
    }
    auto const it = std::ranges::find(area.items, *key, [](auto const& item) -> std::string const& { return item.first; });
    if (!value) {
        if (it == area.items.end())
            return StorageChange::None;
        old = std::move(it->second);
        area.items.erase(it);
        ++area.changes;
        return StorageChange::Made;
    }
    if (it != area.items.end() && it->second == *value)
        return StorageChange::None;
    if (limited && !has_room(area, *key, *value, it == area.items.end() ? nullptr : &it->second))
        return StorageChange::NoRoom;
    if (it == area.items.end())
        area.items.emplace_back(*key, *value);
    else
        old = std::exchange(it->second, *value);
    ++area.changes;
    return StorageChange::Made;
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

bool StorageObject::put_item(std::string key, std::string value) { return change(key, value) != StorageChange::NoRoom; }

bool StorageObject::remove_item(std::string_view key) { return change(std::string(key), std::nullopt) == StorageChange::Made; }

void StorageObject::clear_items() { change(std::nullopt, std::nullopt); }

// An item is reached as a property unless the interface, or an object it
// inherits from, has one of that name (WebIDL's "named property visibility").
std::optional<std::string> StorageObject::shown_as_property(js::PropertyKey const& key) const
{
    if (!key.is_string())
        return std::nullopt;
    std::optional<std::string> value = find(key.is_index() ? std::to_string(key.as_index()) : key.as_atom()->to_utf8());
    if (value && (Object::get_own_property(key) || (prototype() != nullptr && prototype()->has_property(key))))
        return std::nullopt;
    return value;
}

std::optional<js::PropertyDescriptor> StorageObject::get_own_property(js::PropertyKey const& key) const
{
    js::Heap::NoCollect const guard(*heap()); // a fresh string the caller has not rooted yet
    if (std::optional<std::string> const value = shown_as_property(key))
        return js::PropertyDescriptor::data(js::Value::string(heap()->string(*value)), js::default_attributes);
    return Object::get_own_property(key);
}

std::optional<js::Value> StorageObject::get(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& receiver)
{
    if (std::optional<std::string> const value = shown_as_property(key))
        return js::Value::string(interpreter.string(*value));
    return Object::get(interpreter, key, receiver);
}

std::optional<bool> StorageObject::set(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& value, js::Value const& receiver)
{
    // (The named setter takes every string, one the interface has a member
    // by as well: WebIDL §3.9.2.)
    if (!key.is_string() || !receiver.is_object() || receiver.as_object() != this)
        return Object::set(interpreter, key, value, receiver);
    std::optional<js::JsString*> const text = interpreter.to_string(value);
    if (!text)
        return std::nullopt;
    std::string const name = key.is_index() ? std::to_string(key.as_index()) : key.as_atom()->to_utf8();
    if (!put_item(name, (*text)->to_utf8())) {
        no_room(interpreter, name);
        return std::nullopt;
    }
    return true;
}

bool StorageObject::delete_property(js::PropertyKey const& key)
{
    if (key.is_string()) {
        std::string const name = key.is_index() ? std::to_string(key.as_index()) : key.as_atom()->to_utf8();
        if (shown_as_property(key) && remove_item(name))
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

// "Broadcast": to each document over the area but the one that changed it.
void tell_listeners(StorageArea const* const changed, StorageListener const* const but, std::optional<std::string> const& key,
    std::optional<std::string> const& old_value, std::optional<std::string> const& new_value, std::string const& url)
{
    std::vector<std::shared_ptr<StorageListener>> told;
    {
        Listeners& list = listeners();
        std::lock_guard<std::mutex> const lock(list.mutex);
        std::erase_if(list.open, [](std::shared_ptr<StorageListener> const& l) { return l->alive.expired(); });
        for (std::shared_ptr<StorageListener> const& listener : list.open) {
            if (listener.get() != but && (listener->local == changed || listener->session == changed))
                told.push_back(listener);
        }
    }
    for (std::shared_ptr<StorageListener> const& listener : told) {
        auto deliver = [listener, key, old_value, new_value, url, area = changed] {
            if (listener->alive.expired())
                return;
            Realm::Internals& in = *listener->internals;
            if (in.ended || in.discarded)
                return;
            Realm::Internals::Entry const entry(in);
            js::Interpreter::Roots const roots(in.interpreter);
            EventObject* const event = in.new_event("StorageEvent", "storage", false, false);
            in.interpreter.root(js::Value::object(event));
            event->is_trusted = true;
            auto const text = [&in](std::optional<std::string> const& value) {
                return value ? in.interpreter.root(in.string(*value)) : js::Value::null();
            };
            js::Value const named = text(key);
            js::Value const now = text(new_value);
            js::Value const before = text(old_value);
            js::Value const from = text(url);
            js::Object* const storage = listener->local == area ? in.local_storage_object : in.session_storage_object;
            event->members = { named, now, before, js::Value::object(storage), from };
            in.dispatch(*event, in.window_proxy());
        };
        std::function<void()> wake;
        {
            std::lock_guard<std::mutex> const lock(listener->remote->mutex);
            listener->remote->tasks.push_back(std::move(deliver));
            wake = listener->remote->wake;
        }
        if (wake)
            wake();
    }
}

}

void storage_changed_elsewhere(StorageArea const& area, std::optional<std::string> const& key, std::optional<std::string> const& old_value,
    std::optional<std::string> const& new_value, std::string const& url)
{
    tell_listeners(&area, nullptr, key, old_value, new_value, url);
}

StorageChange StorageObject::change(std::optional<std::string> const& key, std::optional<std::string> const& value)
{
    Realm::Internals& source = static_cast<Realm*>(m_realm->host_defined)->internals().main_world();
    StorageArea& storage = area();
    bool const a_copy = static_cast<bool>(storage.ask_first);
    std::string const url = m_backing != nullptr ? source.url.serialize() : std::string();
    if (a_copy && !storage.ask_first(key, value, url))
        return StorageChange::NoRoom;
    std::optional<std::string> old;
    StorageChange made = StorageChange::None;
    {
        std::lock_guard<std::mutex> const lock(storage_areas_mutex());
        made = change_storage(storage, key, value, old, !a_copy);
    }
    if (made == StorageChange::Made && m_backing != nullptr)
        tell_listeners(m_backing, source.storage_listener.get(), key, old, value, url);
    return made;
}

std::string storage_within(Realm::Internals& in)
{
    Realm::Internals* page = &in.main_world();
    net::Url const& own = page->origin_url;
    while (page->parent_realm != nullptr)
        page = &page->parent_realm->main_world();
    auto const extension = [](net::Url const& url) { return url.scheme == "chrome-extension" || url.scheme == "moz-extension"; };
    // (A page that is itself in a frame of another page: under the tab's site.)
    if (!page->hooks.embedder_site.empty() && !extension(own))
        return page->hooks.embedder_site == net::site_of(own) ? std::string() : "^" + page->hooks.embedder_site;
    if (&page->origin_url == &own || extension(own) || extension(page->origin_url))
        return {};
    std::string const site = net::site_of(page->origin_url);
    return site == net::site_of(own) ? std::string() : "^" + site;
}

void attach_storage(Realm::Internals& in)
{
    // localStorage is the host's area for the origin when it keeps one — a
    // page at an opaque origin (data:) has none to share — and sessionStorage
    // the tab's for the origin, else the document's own.
    auto* const local = static_cast<StorageObject*>(in.local_storage_object);
    auto* const session = static_cast<StorageObject*>(in.session_storage_object);
    if (local == nullptr || session == nullptr || (in.sandbox_flags & sandboxing::origin))
        return;
    // Local files share one area, as the browsers give them.
    std::string const origin = in.url.scheme == "file" ? std::string("file://") : in.origin_url.serialize_origin();
    if (origin == "null")
        return;
    std::string const place = origin + storage_within(in);
    if (in.hooks.local_storage)
        local->set_backing(in.hooks.local_storage(place));
    if (in.hooks.session_storage)
        session->set_backing(in.hooks.session_storage(place));
    if (in.world_of != nullptr)
        return;
    bool const first = !in.storage_listener;
    if (first) {
        in.storage_listener = std::make_shared<StorageListener>();
        in.storage_listener->remote = in.agent.remote_tasks;
        in.storage_listener->alive = in.alive;
        in.storage_listener->internals = &in;
    }
    in.storage_listener->local = local->backing();
    in.storage_listener->session = session->backing();
    if (first) {
        Listeners& list = listeners();
        std::lock_guard<std::mutex> const lock(list.mutex);
        list.open.push_back(in.storage_listener);
    }
}

void install_storage(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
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
        if (!(*storage)->put_item(*key, std::move(*value)))
            return no_room(interp, *key);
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
    // A document sandboxed into an opaque origin has neither: reading one is a
    // SecurityError, as there is no storage key for such an origin.
    in.local_storage_object = interpreter.heap().allocate<StorageObject>(storage_proto, in.realm_record);
    in.session_storage_object = interpreter.heap().allocate<StorageObject>(storage_proto, in.realm_record);
    attach_storage(in);
    js::Object* const global = interpreter.global();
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
}

}
