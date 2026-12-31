#include "bindings/Internal.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Messages between an extension's service worker and its pages: what
// ServiceWorker.postMessage and Client.postMessage are made of (Service
// Workers §3.1.3 and §4.2.4; the objects themselves are in Extension.js).
//
// Every page of such an extension, and its worker, has a place under a name
// it is written to by. A message is a structured clone and may transfer
// ports; it is read in a task of the receiver's loop, which may be on
// another thread. What is sent to the worker before it has its place is kept
// for it, as a browser keeps it until the worker has started.

namespace sashfold::bindings {

namespace {

constexpr std::string_view receiver_name = "extension posts";
constexpr std::string_view worker_place = "worker";
constexpr std::size_t most_kept = 256;

// Touched only under the list's lock, but for the realm, which only the
// thread of its own agent touches, and only while it lives.
struct Place {
    std::string key; // the storage partition and the origin
    std::string name;
    std::string url;
    std::shared_ptr<Agent::RemoteTasks> remote;
    std::weak_ptr<bool> alive;
    Realm::Internals* internals = nullptr;
};

struct Post {
    std::string from;
    std::shared_ptr<SerializedMessage const> message;
};

struct Places {
    std::mutex mutex;
    std::vector<std::shared_ptr<Place>> open;
    std::map<std::string, std::deque<Post>> kept; // for a worker still to start, by key
};

Places& places()
{
    // Never destroyed: a page's thread may still be running as the process exits.
    static auto* const list = new Places;
    return *list;
}

std::string key_of(Realm::Internals& in)
{
    return in.hooks.storage_partition + '\n' + in.origin_url.serialize_origin();
}

void deliver(std::shared_ptr<Place> const& place, Post post)
{
    auto read = [place, post = std::move(post)] {
        if (place->alive.expired())
            return;
        Realm::Internals& in = *place->internals;
        if (in.ended || in.discarded)
            return;
        auto const found = in.window_values.find(std::string(receiver_name));
        if (found == in.window_values.end() || !js::Interpreter::is_callable(found->second))
            return;
        Realm::Internals::Entry const entry(in);
        js::Interpreter& interp = in.interpreter;
        js::Interpreter::Roots const roots(interp);
        js::Value const receiver = interp.root(found->second);
        std::optional<Deserialized> const received = structured_deserialize(in, *post.message);
        if (!received) {
            interp.clear_exception();
            js::Value const arguments[] = { interp.root(in.string(post.from)) };
            in.call_reporting(receiver, js::Value::undefined(), arguments, "extension message");
            return;
        }
        std::vector<js::Value> ports;
        for (js::Value const& moved : received->transferred) {
            if (moved.is_object() && dynamic_cast<MessagePortObject*>(moved.as_object()) != nullptr)
                ports.push_back(moved);
        }
        js::Value const arguments[] = { interp.root(in.string(post.from)), received->value, interp.root(js::Value::object(interp.new_array(ports))) };
        in.call_reporting(receiver, js::Value::undefined(), arguments, "extension message");
    };
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> const lock(place->remote->mutex);
        place->remote->tasks.push_back(std::move(read));
        wake = place->remote->wake;
    }
    if (wake)
        wake();
}

// receive(name, url, function): this realm's place, and what is called with
// each message: who sent it, the value and its ports, or the sender alone
// for one that could not be read.
Native receive(js::Interpreter& interp, js::Value const&, Args args)
{
    Realm::Internals& in = internals_of(interp);
    std::optional<std::string> name = in.to_utf8(js::argument(args, 0));
    std::optional<std::string> url = name ? in.to_utf8(js::argument(args, 1)) : std::nullopt;
    if (!url)
        return std::nullopt;
    in.window_values[std::string(receiver_name)] = js::argument(args, 2);
    auto place = std::make_shared<Place>();
    place->key = key_of(in);
    place->name = std::move(*name);
    place->url = std::move(*url);
    place->remote = in.agent.remote_tasks;
    place->alive = in.alive;
    place->internals = &in;
    std::deque<Post> kept;
    {
        Places& list = places();
        std::lock_guard<std::mutex> const lock(list.mutex);
        std::erase_if(list.open, [&](std::shared_ptr<Place> const& one) {
            return one->alive.expired() || (one->key == place->key && one->name == place->name);
        });
        list.open.push_back(place);
        if (place->name == worker_place) {
            if (auto const waiting = list.kept.find(place->key); waiting != list.kept.end()) {
                kept = std::move(waiting->second);
                list.kept.erase(waiting);
            }
        }
        // (Under the lock, so that nothing sent from now on is read before them.)
        for (Post& post : kept)
            deliver(place, std::move(post));
    }
    return js::Value::undefined();
}

// post(to, from, message, transfer or options).
Native post(js::Interpreter& interp, js::Value const&, Args args)
{
    Realm::Internals& in = internals_of(interp);
    js::Interpreter::Roots const roots(interp);
    std::optional<std::string> const to = in.to_utf8(js::argument(args, 0));
    std::optional<std::string> from = to ? in.to_utf8(js::argument(args, 1)) : std::nullopt;
    if (!from)
        return std::nullopt;
    std::optional<std::vector<js::Value>> const transfer = transfer_or_options(in, js::argument(args, 3));
    if (!transfer)
        return std::nullopt;
    std::shared_ptr<SerializedMessage const> message = structured_serialize_for_another_agent(in, js::argument(args, 2), *transfer);
    if (!message)
        return std::nullopt;
    Post sent { std::move(*from), std::move(message) };
    std::string const key = key_of(in);
    Places& list = places();
    std::lock_guard<std::mutex> const lock(list.mutex);
    for (std::shared_ptr<Place> const& place : list.open) {
        if (!place->alive.expired() && place->key == key && place->name == *to) {
            deliver(place, std::move(sent));
            return js::Value::undefined();
        }
    }
    if (*to == worker_place) {
        std::deque<Post>& kept = list.kept[key];
        if (kept.size() < most_kept)
            kept.push_back(std::move(sent));
    }
    return js::Value::undefined();
}

// clients(): [name, url] of each of the extension's pages.
Native clients(js::Interpreter& interp, js::Value const&, Args)
{
    Realm::Internals& in = internals_of(interp);
    js::Interpreter::Roots const roots(interp);
    std::string const key = key_of(in);
    std::vector<std::pair<std::string, std::string>> found;
    {
        Places& list = places();
        std::lock_guard<std::mutex> const lock(list.mutex);
        for (std::shared_ptr<Place> const& place : list.open) {
            if (!place->alive.expired() && place->key == key && place->name != worker_place)
                found.emplace_back(place->name, place->url);
        }
    }
    std::vector<js::Value> all;
    for (auto const& [name, url] : found) {
        js::Value const parts[] = { interp.root(in.string(name)), interp.root(in.string(url)) };
        all.push_back(interp.root(js::Value::object(interp.new_array(parts))));
    }
    return js::Value::object(interp.new_array(all));
}

}

void add_extension_posts(js::Interpreter& interpreter, js::Object& bridge)
{
    auto const put = [&](std::string_view name, int length, auto function) {
        bridge.put(interpreter.key(name), interpreter.root(js::Value::object(interpreter.new_native("", length, function))), js::builtin_attributes);
    };
    put("receive", 3, receive);
    put("post", 4, post);
    put("clients", 0, clients);
}

}
