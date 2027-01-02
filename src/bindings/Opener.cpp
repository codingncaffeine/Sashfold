// A window a page opened and the page that opened it, when the two are tabs
// whose documents run on threads of their own (HTML §7.3.1.2, auxiliary
// browsing contexts). Neither side's heap is reachable from the other: each
// holds the other as a remote window, an object with the window's
// CrossOriginProperties (HTML §7.2.3.2) and nothing more, as a window of
// another origin is shown, whatever the two documents' origins. Its members
// act through the OpenerLink the two share: a message is serialized for
// another agent and delivered by a task on the other side's thread to the
// document it shows then; `closed` is the opened tab's being gone; close(),
// focus() and a navigation are asked of the other side's host.
//
// A same-origin popup is shown the same way: its document is not reachable
// through the proxy as it is in a browser that runs both on one thread.

#include "bindings/Internal.h"
#include "core/Ascii.h"

#include <mutex>

namespace sashfold::bindings {

// --- The link ----------------------------------------------------------------------------------

std::shared_ptr<OpenerLink> make_opener_link()
{
    return std::make_shared<OpenerLink>();
}

void opened_window_closed(OpenerLink& link)
{
    if (!link.closed.exchange(true) && link.closes)
        link.closes(true);
}

void opener_window_closed(OpenerLink& link)
{
    if (!link.opener_gone.exchange(true) && link.closes)
        link.closes(false);
}

std::shared_ptr<OpenerLink> make_opener_link_elsewhere(OpenerLinkName name, std::function<void(bool opened)> closes)
{
    std::shared_ptr<OpenerLink> link = make_opener_link();
    link->name = name;
    link->closes = std::move(closes);
    return link;
}

OpenerLinkName opener_link_name(OpenerLink const& link) { return link.name; }

void OpenerLink::send(int side, std::function<void(Realm::Internals&)> task)
{
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> const lock(mutex);
        End& end = ends[side];
        std::shared_ptr<Agent::RemoteTasks> tasks = end.tasks.lock();
        if (!tasks || end.alive.expired()) {
            // No document there yet (the opened tab is still loading), or the
            // one there has gone: the next one takes it.
            end.waiting.push_back(std::move(task));
            return;
        }
        hand_over(end, *tasks, std::move(task));
        std::lock_guard<std::mutex> const task_lock(tasks->mutex);
        wake = tasks->wake;
    }
    if (wake)
        wake();
}

// The caller holds the link's lock.
void OpenerLink::hand_over(End& end, Agent::RemoteTasks& tasks, std::function<void(Realm::Internals&)> task)
{
    std::lock_guard<std::mutex> const lock(tasks.mutex);
    tasks.tasks.push_back([realm = end.realm, alive = end.alive, task = std::move(task)] {
        // Run on that document's thread, while it lives.
        if (std::shared_ptr<bool> const living = alive.lock(); living && *living)
            task(*realm);
    });
}

void OpenerLink::attach(int side, Realm::Internals& in)
{
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> const lock(mutex);
        End& end = ends[side];
        end.realm = &in;
        end.alive = in.alive;
        end.tasks = in.agent.remote_tasks;
        std::deque<std::function<void(Realm::Internals&)>> waiting;
        waiting.swap(end.waiting);
        for (auto& task : waiting)
            hand_over(end, *in.agent.remote_tasks, std::move(task));
        if (!waiting.empty()) {
            std::lock_guard<std::mutex> const task_lock(in.agent.remote_tasks->mutex);
            wake = in.agent.remote_tasks->wake;
        }
    }
    if (wake)
        wake();
}

namespace {

constexpr CrossOriginProperty remote_window_properties[] = {
    { "window", false, true, false, 0 },
    { "self", false, true, false, 0 },
    { "location", false, true, true, 0 },
    { "close", true, false, false, 0 },
    { "closed", false, true, false, 0 },
    { "focus", true, false, false, 0 },
    { "blur", true, false, false, 0 },
    { "frames", false, true, false, 0 },
    { "length", false, true, false, 0 },
    { "top", false, true, false, 0 },
    { "opener", false, true, false, 0 },
    { "parent", false, true, false, 0 },
    { "postMessage", true, false, false, 1 },
};

constexpr CrossOriginProperty remote_location_properties[] = {
    { "href", false, false, true, 0 },
    { "replace", true, false, false, 1 },
};

// A window or a location in another agent (above): its members are those of
// `members`, an object of this realm's that no script sees, shown as HTML
// shows a cross-origin window's or location's; everything else is a
// SecurityError.
class RemoteObject final : public CrossOriginObject {
public:
    RemoteObject(js::Object& members, js::RealmRecord& realm, bool is_location)
        : CrossOriginObject(members, realm)
        , m_location(is_location)
    {
    }

    using CrossOriginObject::define_own_property;
    using CrossOriginObject::delete_property;
    using CrossOriginObject::get_own_property;
    using CrossOriginObject::has_property;
    using CrossOriginObject::own_keys;

    std::optional<js::Object*> get_prototype_of(js::Interpreter&) override { return static_cast<js::Object*>(nullptr); }
    std::optional<bool> set_prototype_of(js::Interpreter&, js::Object* prototype) override { return prototype == nullptr; }
    std::optional<bool> is_extensible(js::Interpreter&) override { return true; }
    std::optional<bool> prevent_extensions(js::Interpreter&) override { return false; }
    std::optional<std::optional<js::PropertyDescriptor>> get_own_property(js::Interpreter& interpreter, js::PropertyKey const& key) override
    {
        if (std::optional<js::PropertyDescriptor> const shown = cross_origin_property(interpreter, key))
            return shown;
        return cross_origin_fallback(interpreter, key);
    }
    js::Object* stands_for_own_property(js::Interpreter&, js::PropertyKey const&) override { return nullptr; }
    js::Object* forwards_named_access(js::Interpreter&) override { return nullptr; }
    std::optional<bool> define_own_property(js::Interpreter& interpreter, js::PropertyKey const&, js::PropertyDescriptor const&) override
    {
        refuse(interpreter);
        return std::nullopt;
    }
    std::optional<bool> delete_property(js::Interpreter& interpreter, js::PropertyKey const&) override
    {
        refuse(interpreter);
        return std::nullopt;
    }
    std::optional<std::vector<js::PropertyKey>> own_keys(js::Interpreter& interpreter) override { return cross_origin_keys(interpreter); }
    std::optional<js::Value> get(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& receiver) override
    {
        return cross_origin_get(interpreter, key, receiver);
    }
    std::optional<bool> set(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& value, js::Value const& receiver) override
    {
        return cross_origin_set(interpreter, key, value, receiver);
    }

protected:
    std::span<CrossOriginProperty const> cross_origin_properties() const override
    {
        if (m_location)
            return remote_location_properties;
        return remote_window_properties;
    }
    std::optional<js::PropertyDescriptor> original_member(js::Interpreter&, std::string_view name) const override
    {
        return target()->get_own_property(js::PropertyKey::atom(target()->heap()->atom(name)));
    }

private:
    static void refuse(js::Interpreter& interpreter) { throw_security_error(interpreter); }
    bool m_location;
};

// The document's navigation as the other side asks for it: to `url`, as a
// script of `asking` navigating it (a cross-origin Location's href setter
// and replace()).
void navigate_from_afar(Realm::Internals& in, net::Url const& url)
{
    in.navigate_from_location(url, in, { .script = true });
}

std::optional<js::Value> post_remote(js::Interpreter& interp, std::shared_ptr<OpenerLink> const& link, int side, Args args)
{
    Realm::Internals& sender = internals_of(interp);
    js::Value const data = js::argument(args, 0);
    js::Value const target_argument = js::argument(args, 1);
    std::optional<std::string> target_text;
    js::Value transfer_argument = js::Value::undefined();
    if (args.size() < 3 && (target_argument.is_object() || target_argument.is_nullish())) {
        transfer_argument = target_argument;
        if (target_argument.is_object()) {
            std::optional<js::Value> const member = interp.get(*target_argument.as_object(), interp.key("targetOrigin"));
            if (!member)
                return std::nullopt;
            if (!member->is_undefined()) {
                target_text = sender.to_utf8(*member);
                if (!target_text)
                    return std::nullopt;
            }
        }
    } else {
        target_text = sender.to_utf8(target_argument);
        if (!target_text)
            return std::nullopt;
        transfer_argument = js::argument(args, 2);
    }
    std::optional<std::vector<js::Value>> const transfer = transfer_or_options(sender, transfer_argument);
    if (!transfer)
        return std::nullopt;
    std::string const sender_origin = sender.origin_url.serialize_origin();
    std::optional<std::string> required;
    if (!target_text || *target_text == "/") {
        required = sender_origin;
    } else if (*target_text != "*") {
        std::optional<net::Url> const parsed = net::parse_url(*target_text);
        if (!parsed)
            return sender.throw_dom_exception("SyntaxError",
                "Failed to execute 'postMessage' on 'Window': Invalid target origin '" + *target_text + "' in a call to 'postMessage'.");
        required = parsed->serialize_origin();
    }
    std::shared_ptr<SerializedMessage const> const message = structured_serialize_for_another_agent(sender, data, *transfer);
    if (!message)
        return std::nullopt;
    if (link->severed.load() || link->closed.load())
        return js::Value::undefined();
    int const from = 1 - side;
    link->send(side, [link, message, required, sender_origin, from](Realm::Internals& target) {
        if (required) {
            std::string const own = target.origin_url.serialize_origin();
            if (own == "null" || *required == "null" || *required != own)
                return;
        }
        Realm::Internals::HostEntry const host(target.agent);
        js::Interpreter::RealmScope const inside(target.interpreter, target.realm_record);
        js::Interpreter::Roots const roots(target.interpreter);
        js::Value const source = remote_window(target, link, from);
        target.interpreter.root(source);
        js::Object* const window = target.window_proxy();
        std::optional<Deserialized> const received = structured_deserialize(target, *message);
        if (!received) {
            deliver_message_error(target, window, sender_origin, source);
            return;
        }
        deliver_message(target, window, received->value, sender_origin, source, received->transferred);
    });
    return js::Value::undefined();
}

std::optional<std::string> url_argument(Realm::Internals& in, js::Value const& value, std::optional<net::Url>& out)
{
    std::optional<std::string> const text = in.to_utf8(value);
    if (!text)
        return std::nullopt;
    out = net::parse_url(*text, &in.base_url());
    return *text;
}

// The members object behind a remote window: each member a native over the link.
js::Object* window_members(Realm::Internals& in, std::shared_ptr<OpenerLink> const& link, int side)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    js::Object* const members = interpreter.new_object(nullptr);
    auto itself = [link, side](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return remote_window(internals_of(interp), link, side);
    };
    for (std::string_view const name : { "window", "self", "frames", "top", "parent" })
        define_attribute(interpreter, *members, name, itself);
    define_attribute(interpreter, *members, "closed", [link, side](js::Interpreter&, js::Value const&, Args) -> Native {
        // The opened window is closed once its tab is gone; the opener's
        // window, as the opened one sees it, while it is severed.
        return js::Value::boolean(side == OpenerLink::opened_side ? link->closed.load() : link->opener_gone.load());
    });
    define_attribute(interpreter, *members, "length", [](js::Interpreter&, js::Value const&, Args) -> Native {
        return js::Value::number(0);
    });
    define_attribute(interpreter, *members, "opener", [link, side](js::Interpreter& interp, js::Value const&, Args) -> Native {
        // The opened window's opener is this window.
        if (side == OpenerLink::opened_side && !link->severed.load())
            return js::Value::object(internals_of(interp).window_proxy());
        return js::Value::null();
    });
    define_attribute(
        interpreter, *members, "location",
        [link, side](js::Interpreter& interp, js::Value const&, Args) -> Native {
            return remote_location(internals_of(interp), link, side);
        },
        [link, side](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            Realm::Internals& here = internals_of(interp);
            std::optional<net::Url> url;
            std::optional<std::string> const text = url_argument(here, js::argument(args, 0), url);
            if (!text)
                return std::nullopt;
            if (!url)
                return here.throw_dom_exception("SyntaxError", "'" + *text + "' is not a valid URL.");
            link->send(side, [target = *url](Realm::Internals& there) { navigate_from_afar(there, target); });
            return js::Value::undefined();
        });
    define_operation(interpreter, *members, "postMessage", 1, [link, side](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        return post_remote(interp, link, side, args);
    });
    define_operation(interpreter, *members, "close", 0, [link, side](js::Interpreter&, js::Value const&, Args) -> Native {
        // A script may close the window it opened (HTML §7.2.2.1 "script-closable").
        if (side == OpenerLink::opened_side && !link->closed.load()) {
            link->send(side, [](Realm::Internals& there) {
                if (there.hooks.close_window)
                    there.hooks.close_window();
            });
        }
        return js::Value::undefined();
    });
    define_operation(interpreter, *members, "focus", 0, [link, side](js::Interpreter&, js::Value const&, Args) -> Native {
        link->send(side, [](Realm::Internals& there) {
            if (there.hooks.focus_window)
                there.hooks.focus_window();
        });
        return js::Value::undefined();
    });
    define_operation(interpreter, *members, "blur", 0, [](js::Interpreter&, js::Value const&, Args) -> Native {
        return js::Value::undefined();
    });
    return members;
}

js::Object* location_members(Realm::Internals& in, std::shared_ptr<OpenerLink> const& link, int side)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    js::Object* const members = interpreter.new_object(nullptr);
    auto const go = [link, side](js::Interpreter& interp, Args args) -> Native {
        Realm::Internals& here = internals_of(interp);
        std::optional<net::Url> url;
        std::optional<std::string> const text = url_argument(here, js::argument(args, 0), url);
        if (!text)
            return std::nullopt;
        if (!url)
            return here.throw_dom_exception("SyntaxError", "'" + *text + "' is not a valid URL.");
        link->send(side, [target = *url](Realm::Internals& there) { navigate_from_afar(there, target); });
        return js::Value::undefined();
    };
    define_attribute(
        interpreter, *members, "href", [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::undefined(); },
        [go](js::Interpreter& interp, js::Value const&, Args args) -> Native { return go(interp, args); });
    define_operation(interpreter, *members, "replace", 1, [go](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        return go(interp, args);
    });
    return members;
}

js::Value remote_object(Realm::Internals& in, std::shared_ptr<OpenerLink> const& link, int side, bool location)
{
    for (Realm::Internals::RemoteWindow const& kept : in.remote_windows) {
        if (kept.link == link && kept.side == side && kept.location == location)
            return js::Value::object(kept.object);
    }
    js::Interpreter::Roots const roots(in.interpreter);
    js::Object* const members = location ? location_members(in, link, side) : window_members(in, link, side);
    in.interpreter.root(js::Value::object(members));
    js::Heap::NoCollect const guard(in.interpreter.heap());
    auto* const object = in.interpreter.heap().allocate<RemoteObject>(*members, *in.realm_record, location);
    in.remote_windows.push_back(Realm::Internals::RemoteWindow { link, side, location, object });
    return js::Value::object(object);
}

}

js::Value remote_window(Realm::Internals& in, std::shared_ptr<OpenerLink> const& link, int side)
{
    return remote_object(in, link, side, false);
}

js::Value remote_location(Realm::Internals& in, std::shared_ptr<OpenerLink> const& link, int side)
{
    return remote_object(in, link, side, true);
}

// The opener and opened links a top-level document's realm is given: it is
// now the document each shows to the other side. A popup whose own or whose
// opener's Cross-Origin-Opener-Policy keeps other origins out is cut off
// from its opener (HTML §7.1.3.1, simplified to the two documents' origins).
void attach_opener_links(Realm::Internals& in)
{
    for (std::shared_ptr<OpenerLink> const& link : in.hooks.opened) {
        if (!link)
            continue;
        link->attach(OpenerLink::opener_side, in);
        std::lock_guard<std::mutex> const lock(link->mutex);
        link->opener_origin = in.origin_url.serialize_origin();
        link->opener_policy = in.hooks.policy ? in.hooks.policy->opener_policy() : net::OpenerPolicy::UnsafeNone;
    }
    if (std::shared_ptr<OpenerLink> const& link = in.hooks.opener) {
        std::string const own = in.origin_url.serialize_origin();
        net::OpenerPolicy const policy = in.hooks.policy ? in.hooks.policy->opener_policy() : net::OpenerPolicy::UnsafeNone;
        {
            std::lock_guard<std::mutex> const lock(link->mutex);
            bool const same = !link->opener_origin.empty() && link->opener_origin == own && own != "null";
            bool const popup_keeps_out = policy != net::OpenerPolicy::UnsafeNone;
            bool const opener_keeps_out = link->opener_policy == net::OpenerPolicy::SameOrigin;
            if (!same && (popup_keeps_out || opener_keeps_out))
                link->severed.store(true);
        }
        link->attach(OpenerLink::opened_side, in);
    }
}

void trace_remote_windows(Realm::Internals& in, js::Tracer& tracer)
{
    for (Realm::Internals::RemoteWindow const& kept : in.remote_windows)
        tracer.visit(kept.object);
}

}
