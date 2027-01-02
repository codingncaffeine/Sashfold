#include "bindings/Internal.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// The Web Locks API: navigator.locks. A name is held by one script of an
// origin at a time (or shared by several), whichever tab, frame or worker
// it runs in, for as long as the promise its callback answers is pending.
// Sites choose the tab that keeps a connection, or the one that writes a
// store, with it.
//
// What is held and what waits is one list for the process, behind a lock,
// as agents run on threads of their own: a request is granted there and the
// grant told to its agent, in whose loop its callback then runs.

namespace sashfold::bindings {

namespace {

class LockRequestObject;

struct Request {
    std::string key; // the storage partition, the origin, then the name
    std::string name;
    bool shared = false;
    std::string client;
    std::shared_ptr<Agent::RemoteTasks> remote;
    std::weak_ptr<bool> alive;
    Realm::Internals* internals = nullptr; // touched on its own thread alone
    LockRequestObject* object = nullptr; // the same
};

struct Table {
    std::mutex mutex;
    std::vector<std::shared_ptr<Request>> held;
    std::vector<std::shared_ptr<Request>> waiting; // in the order they asked
    std::uint64_t next_client = 1;
};

Table& table()
{
    // Never destroyed: an agent's thread may still let a lock go as the
    // process exits.
    static auto* const kept = new Table;
    return *kept;
}

// Lock (§3.2): a name and how it is held, for the callback to look at.
class LockObject final : public js::Object {
public:
    explicit LockObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    std::string name;
    bool shared = false;
};

// A request as its realm knows it: the callback, the promise request()
// answered, and the signal that may take it back.
class LockRequestObject final : public js::Object {
public:
    LockRequestObject()
        : Object(nullptr, Class::Host)
    {
    }
    std::shared_ptr<Request> request;
    js::Value callback;
    js::Value resolve;
    js::Value reject;
    js::Value signal;
    bool granted = false;
    bool over = false;
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        for (js::Value const* value : { &callback, &resolve, &reject, &signal })
            tracer.visit(*value);
    }
};

// What the names are apart by: the origin, within the page's storage
// partition (a container's or a private tab's locks are its own).
std::string origin_key(Realm::Internals& in)
{
    Origin const origin = document_origin(in);
    return in.hooks.storage_partition + storage_within(in) + '\n'
        + (origin.opaque() ? "null:" + std::to_string(origin.opaque_id) : in.origin_url.serialize_origin());
}

void run_granted(Realm::Internals& in, LockRequestObject& object);

void tell(std::shared_ptr<Request> const& request)
{
    auto granted = [request] {
        if (request->alive.expired() || request->object == nullptr)
            return;
        Realm::Internals::Entry const entry(*request->internals);
        run_granted(*request->internals, *request->object);
    };
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> const lock(request->remote->mutex);
        request->remote->tasks.push_back(std::move(granted));
        wake = request->remote->wake;
    }
    if (wake)
        wake();
}

bool grantable(Table const& list, Request const& request)
{
    return std::none_of(list.held.begin(), list.held.end(),
        [&](std::shared_ptr<Request> const& held) { return held->key == request.key && !(held->shared && request.shared); });
}

// Grants what can be, in order: a request waits behind any before it for
// the same name.
void advance(Table& list, std::vector<std::shared_ptr<Request>>& granted)
{
    auto const gone = [](std::shared_ptr<Request> const& request) { return request->alive.expired(); };
    std::erase_if(list.held, gone);
    std::erase_if(list.waiting, gone);
    std::vector<std::string> blocked;
    for (std::size_t i = 0; i < list.waiting.size();) {
        std::shared_ptr<Request> const request = list.waiting[i];
        bool const behind = std::find(blocked.begin(), blocked.end(), request->key) != blocked.end();
        if (behind || !grantable(list, *request)) {
            blocked.push_back(request->key);
            ++i;
            continue;
        }
        list.waiting.erase(list.waiting.begin() + static_cast<std::ptrdiff_t>(i));
        list.held.push_back(request);
        granted.push_back(request);
    }
}

void let_go(std::shared_ptr<Request> const& request)
{
    std::vector<std::shared_ptr<Request>> granted;
    {
        Table& list = table();
        std::lock_guard<std::mutex> const lock(list.mutex);
        std::erase(list.held, request);
        std::erase(list.waiting, request);
        advance(list, granted);
    }
    for (std::shared_ptr<Request> const& next : granted)
        tell(next);
}

// The request is done with: nothing holds its object any more.
void finish(Realm::Internals& in, LockRequestObject& object)
{
    object.over = true;
    std::erase(in.lock_requests, &object);
    if (object.request) {
        object.request->object = nullptr;
        let_go(object.request);
    }
}

void answer(js::Interpreter& interp, js::Value const& with, js::Value const& value)
{
    js::Value const given[1] = { value };
    interp.call(with, js::Value::undefined(), given);
}

// Calls the callback with the lock (or with null: not available) and holds
// it until what it answers settles, which is then request()'s answer.
void call_back(Realm::Internals& in, LockRequestObject& object, js::Value const& lock)
{
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    interp.root(js::Value::object(&object));
    interp.root(lock);
    js::Value const given[1] = { lock };
    std::optional<js::Value> const result = interp.call(object.callback, js::Value::undefined(), given);
    std::optional<js::Value> promise;
    if (result) {
        interp.root(*result);
        promise = js::promise_resolve(interp, js::Value::object(interp.intrinsics().promise_constructor), *result);
    }
    if (!promise) {
        js::Value const thrown = interp.take_exception();
        interp.root(thrown);
        finish(in, object);
        answer(interp, object.reject, thrown);
        return;
    }
    interp.root(*promise);
    auto const settled = [&](bool fulfilled) {
        js::ClosureFunction* const closure = interp.new_closure("", 1, { js::Value::object(&object), js::Value::boolean(fulfilled) },
            [](js::Interpreter& inner, js::ClosureFunction& self, js::Value const&, Args arguments) -> Native {
                auto& held = *static_cast<LockRequestObject*>(self.slot(0).as_object());
                if (!held.over) {
                    finish(internals_of(inner), held);
                    answer(inner, self.slot(1).as_boolean() ? held.resolve : held.reject, js::argument(arguments, 0));
                }
                return js::Value::undefined();
            });
        interp.root(js::Value::object(closure));
        return js::Value::object(closure);
    };
    js::Value const fulfilled = settled(true);
    js::Value const rejected = settled(false);
    js::perform_then(interp, *static_cast<js::PromiseObject*>(promise->as_object()), fulfilled, rejected, std::nullopt);
}

void run_granted(Realm::Internals& in, LockRequestObject& object)
{
    if (object.over)
        return;
    object.granted = true;
    auto* const lock = in.interpreter.heap().allocate<LockObject>(in.prototype("Lock"));
    lock->name = object.request->name;
    lock->shared = object.request->shared;
    call_back(in, object, js::Value::object(lock));
}

Native refuse(Realm::Internals& in, std::string_view name, std::string_view message)
{
    return rejected_promise(in.interpreter, dom_exception_value(in, name, message));
}

Native refuse_type(Realm::Internals& in, std::string_view message)
{
    in.interpreter.throw_type_error(message);
    return rejected_promise(in.interpreter, in.interpreter.take_exception());
}

Native request_lock(js::Interpreter& interp, js::Value const&, Args args)
{
    Realm::Internals& in = internals_of(interp);
    js::Interpreter::Roots const roots(interp);
    if (args.size() < 2)
        return refuse_type(in, "Failed to execute 'request' on 'LockManager': 2 arguments required, but only " + std::to_string(args.size()) + " present.");
    std::optional<std::string> const name = in.to_utf8(args[0]);
    if (!name)
        return rejected_promise(interp, interp.take_exception());
    js::Value const options = args.size() > 2 ? args[1] : js::Value::undefined();
    js::Value const callback = args.size() > 2 ? args[2] : args[1];
    if (!js::Interpreter::is_callable(callback))
        return refuse_type(in, "Failed to execute 'request' on 'LockManager': The callback provided is not a function.");
    bool shared = false;
    bool if_available = false;
    bool steal = false;
    js::Value signal = js::Value::undefined();
    if (options.is_object()) {
        auto const member = [&](std::string_view key) { return interp.get(*options.as_object(), interp.key(key)); };
        std::optional<js::Value> const available = member("ifAvailable");
        std::optional<js::Value> const mode = available ? member("mode") : std::nullopt;
        std::optional<js::Value> const given_signal = mode ? member("signal") : std::nullopt;
        std::optional<js::Value> const stolen = given_signal ? member("steal") : std::nullopt;
        if (!stolen)
            return rejected_promise(interp, interp.take_exception());
        if_available = js::Interpreter::to_boolean(*available);
        steal = js::Interpreter::to_boolean(*stolen);
        signal = *given_signal;
        interp.root(signal);
        bool is_signal = signal.is_undefined();
        for (js::Object* at = signal.is_object() ? signal.as_object()->prototype() : nullptr; at != nullptr && !is_signal; at = at->prototype())
            is_signal = at == in.prototype("AbortSignal");
        if (!is_signal)
            return refuse_type(in, "Failed to execute 'request' on 'LockManager': Failed to read the 'signal' property from 'LockOptions': Failed to convert value to 'AbortSignal'.");
        if (!mode->is_undefined()) {
            std::optional<std::string> const text = in.to_utf8(*mode);
            if (!text)
                return rejected_promise(interp, interp.take_exception());
            if (*text != "shared" && *text != "exclusive")
                return refuse_type(in, "Failed to execute 'request' on 'LockManager': The provided value '" + *text + "' is not a valid enum value of type LockMode.");
            shared = *text == "shared";
        }
    }
    if (document_origin(in).opaque())
        return refuse(in, "SecurityError", "Failed to execute 'request' on 'LockManager': Access to the Locks API is denied in this context.");
    if (name->starts_with('-'))
        return refuse(in, "NotSupportedError", "Failed to execute 'request' on 'LockManager': Names cannot start with '-'.");
    if (steal && if_available)
        return refuse(in, "NotSupportedError", "Failed to execute 'request' on 'LockManager': The 'steal' and 'ifAvailable' options cannot be used together.");
    if (steal && shared)
        return refuse(in, "NotSupportedError", "Failed to execute 'request' on 'LockManager': The 'steal' option may only be used with 'exclusive' locks.");
    if (signal.is_object() && (steal || if_available))
        return refuse(in, "NotSupportedError", "Failed to execute 'request' on 'LockManager': The 'signal' option cannot be used with 'steal' or 'ifAvailable'.");
    if (signal.is_object()) {
        std::optional<js::Value> const aborted = interp.get(*signal.as_object(), interp.key("aborted"));
        if (aborted && js::Interpreter::to_boolean(*aborted)) {
            std::optional<js::Value> const reason = interp.get(*signal.as_object(), interp.key("reason"));
            return rejected_promise(interp, reason ? *reason : interp.take_exception());
        }
    }
    std::optional<js::PromiseCapability> const capability = js::new_promise_capability(interp, js::Value::object(interp.intrinsics().promise_constructor));
    if (!capability)
        return std::nullopt;
    interp.root(capability->promise);
    interp.root(capability->resolve);
    interp.root(capability->reject);
    auto* const object = interp.heap().allocate<LockRequestObject>();
    interp.root(js::Value::object(object));
    object->callback = callback;
    object->resolve = capability->resolve;
    object->reject = capability->reject;
    object->signal = signal;
    in.lock_requests.push_back(object);

    auto request = std::make_shared<Request>();
    request->key = origin_key(in) + '\n' + *name;
    request->name = *name;
    request->shared = shared;
    request->remote = in.agent.remote_tasks;
    request->alive = in.alive;
    request->internals = &in;
    request->object = object;
    object->request = request;
    std::vector<std::shared_ptr<Request>> granted;
    std::vector<std::shared_ptr<Request>> robbed;
    bool unavailable = false;
    {
        Table& list = table();
        std::lock_guard<std::mutex> const lock(list.mutex);
        if (in.lock_client.empty())
            in.lock_client = std::to_string(list.next_client++);
        request->client = in.lock_client;
        if (steal) {
            for (std::shared_ptr<Request> const& held : list.held) {
                if (held->key == request->key)
                    robbed.push_back(held);
            }
            std::erase_if(list.held, [&](std::shared_ptr<Request> const& held) { return held->key == request->key; });
            list.waiting.insert(list.waiting.begin(), request);
        } else {
            list.waiting.push_back(request);
        }
        advance(list, granted);
        if (if_available && std::erase(list.waiting, request) != 0)
            unavailable = true;
    }
    // A lock taken away: its holder's promise is rejected, its work goes on.
    for (std::shared_ptr<Request> const& held : robbed) {
        auto lost = [held] {
            if (held->alive.expired() || held->object == nullptr)
                return;
            Realm::Internals& owner = *held->internals;
            Realm::Internals::Entry const entry(owner);
            js::Interpreter::Roots const owner_roots(owner.interpreter);
            LockRequestObject& its = *held->object;
            owner.interpreter.root(js::Value::object(&its));
            finish(owner, its);
            answer(owner.interpreter, its.reject, dom_exception_value(owner, "AbortError", "Lock broken by another request with the 'steal' option."));
        };
        std::function<void()> wake;
        {
            std::lock_guard<std::mutex> const lock(held->remote->mutex);
            held->remote->tasks.push_back(std::move(lost));
            wake = held->remote->wake;
        }
        if (wake)
            wake();
    }
    for (std::shared_ptr<Request> const& next : granted)
        tell(next);
    if (unavailable) {
        // Told null, in a turn of its own as a grant is.
        object->request = nullptr;
        std::erase(in.lock_requests, object);
        in.lock_requests.push_back(object);
        std::weak_ptr<bool> const alive = in.alive;
        in.post_task([&in, object, alive] {
            if (alive.expired())
                return;
            Realm::Internals::Entry const entry(in);
            call_back(in, *object, js::Value::null());
        });
    }
    if (signal.is_object()) {
        js::ClosureFunction* const abort = interp.new_closure("", 1, { js::Value::object(object) },
            [](js::Interpreter& inner, js::ClosureFunction& self, js::Value const&, Args) -> Native {
                auto& held = *static_cast<LockRequestObject*>(self.slot(0).as_object());
                if (held.over || held.granted)
                    return js::Value::undefined();
                js::Interpreter::Roots const inner_roots(inner);
                inner.root(js::Value::object(&held));
                finish(internals_of(inner), held);
                std::optional<js::Value> const reason = inner.get(*held.signal.as_object(), inner.key("reason"));
                answer(inner, held.reject, reason ? *reason : inner.take_exception());
                return js::Value::undefined();
            });
        interp.root(js::Value::object(abort));
        std::optional<js::Value> const listen = interp.get(*signal.as_object(), interp.key("addEventListener"));
        js::Value const given[2] = { in.string("abort"), js::Value::object(abort) };
        if (!listen || !interp.call(*listen, signal, given))
            interp.take_exception();
    }
    return capability->promise;
}

Native query_locks(js::Interpreter& interp, js::Value const&, Args)
{
    Realm::Internals& in = internals_of(interp);
    std::string const prefix = origin_key(in) + '\n';
    js::Interpreter::Roots const roots(interp);
    js::Object* const snapshot = interp.new_object();
    interp.root(js::Value::object(snapshot));
    std::vector<std::shared_ptr<Request>> held;
    std::vector<std::shared_ptr<Request>> waiting;
    {
        Table& list = table();
        std::lock_guard<std::mutex> const lock(list.mutex);
        held = list.held;
        waiting = list.waiting;
    }
    for (auto const& [name, requests] : { std::pair { "held", &held }, std::pair { "pending", &waiting } }) {
        js::ArrayObject* const array = interp.new_array();
        interp.root(js::Value::object(array));
        std::uint32_t count = 0;
        for (std::shared_ptr<Request> const& request : *requests) {
            if (request->alive.expired() || !request->key.starts_with(prefix))
                continue;
            js::Object* const info = interp.new_object();
            array->set_element(count++, js::Value::object(info));
            info->put(interp.key("name"), in.string(request->name));
            info->put(interp.key("mode"), in.string(request->shared ? "shared" : "exclusive"));
            info->put(interp.key("clientId"), in.string(request->client));
        }
        snapshot->put(interp.key(name), js::Value::object(array));
    }
    return resolved_promise(interp, js::Value::object(snapshot));
}

}

void trace_web_locks(Realm::Internals const& in, js::Tracer& tracer)
{
    for (js::Object* const object : in.lock_requests)
        tracer.visit(object);
}

void release_web_locks(Realm::Internals& in)
{
    std::vector<js::Object*> const requests = std::move(in.lock_requests);
    in.lock_requests.clear();
    for (js::Object* const object : requests)
        finish(in, *static_cast<LockRequestObject*>(object));
}

void install_web_locks(Realm::Internals& in)
{
    js::Object* const manager = define_interface(in, "LockManager", nullptr);
    define_promise_operation(in.interpreter, *manager, "request", 2, request_lock);
    define_promise_operation(in.interpreter, *manager, "query", 0, query_locks);
    js::Object* const lock = define_interface(in, "Lock", nullptr);
    define_getter(in, *lock, "name", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const self = this_value.is_object() ? dynamic_cast<LockObject*>(this_value.as_object()) : nullptr;
        return self ? Native(internals_of(interp).string(self->name)) : interp.throw_type_error("Illegal invocation");
    });
    define_getter(in, *lock, "mode", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const self = this_value.is_object() ? dynamic_cast<LockObject*>(this_value.as_object()) : nullptr;
        return self ? Native(internals_of(interp).string(self->shared ? "shared" : "exclusive")) : interp.throw_type_error("Illegal invocation");
    });
}

}
