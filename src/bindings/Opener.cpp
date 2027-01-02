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

#include <deque>
#include <mutex>

namespace sashfold::bindings {

// --- The link ----------------------------------------------------------------------------------

std::shared_ptr<OpenerLink> make_opener_link()
{
    return std::make_shared<OpenerLink>();
}

std::shared_ptr<OpenerLink> make_frame_link()
{
    std::shared_ptr<OpenerLink> link = make_opener_link();
    link->framed = true;
    return link;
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

namespace {

// What a deed is to the document it is done to, on that one's thread.
void carry_out(std::shared_ptr<OpenerLink> const& link, int side, OpenerLink::Deed const& deed, Realm::Internals& target)
{
    if (target.hooks.tied_windows_kept_out && deed.what != WindowDeed::What::Focus)
        return;
    switch (deed.what) {
    case WindowDeed::What::Message: {
        if (deed.required) {
            std::string const own = target.origin_url.serialize_origin();
            if (own == "null" || *deed.required == "null" || *deed.required != own)
                return;
        }
        Realm::Internals::HostEntry const host(target.agent);
        js::Interpreter::RealmScope const inside(target.interpreter, target.realm_record);
        js::Interpreter::Roots const roots(target.interpreter);
        js::Value const source = remote_window(target, link, 1 - side);
        target.interpreter.root(source);
        js::Object* const window = target.window_proxy();
        std::optional<Deserialized> const received = deed.message ? structured_deserialize(target, *deed.message) : std::nullopt;
        if (!received) {
            deliver_message_error(target, window, deed.origin, source);
            return;
        }
        deliver_message(target, window, received->value, deed.origin, source, received->transferred);
        return;
    }
    case WindowDeed::What::Navigate:
        // As a script of the other window's navigating it (a cross-origin
        // Location's href setter and replace()).
        if (deed.url)
            target.navigate_from_location(*deed.url, target, { .script = true, .referrer = deed.referrer, .referrer_given = true });
        return;
    case WindowDeed::What::Close:
        if (target.hooks.close_window)
            target.hooks.close_window();
        return;
    case WindowDeed::What::Focus:
        if (target.hooks.focus_window)
            target.hooks.focus_window();
        return;
    case WindowDeed::What::There:
    case WindowDeed::What::Severed:
    case WindowDeed::What::Disowned: return;
    }
}

}

void OpenerLink::say(int side, WindowDeed deed)
{
    std::function<void(WindowDeed)> says;
    {
        std::lock_guard<std::mutex> const lock(mutex);
        says = ends[side].says;
    }
    if (says)
        says(std::move(deed));
}

void OpenerLink::sever()
{
    if (severed.exchange(true))
        return;
    WindowDeed deed;
    deed.what = WindowDeed::What::Severed;
    deed.to_opened = true; // (the opened window's document is what finds it out)
    say(opened_side, std::move(deed));
}

void OpenerLink::disown()
{
    if (disowned.exchange(true))
        return;
    WindowDeed deed;
    deed.what = WindowDeed::What::Disowned;
    deed.to_opened = true;
    say(opened_side, std::move(deed));
}

void OpenerLink::send(int side, Deed deed)
{
    if (severed.load() || (side == opened_side ? closed.load() : opener_gone.load()))
        return;
    std::function<void()> wake;
    {
        std::unique_lock<std::mutex> lock(mutex);
        End& end = ends[side];
        if (end.away) {
            lock.unlock();
            WindowDeed told;
            told.what = deed.what;
            told.to_opened = side == opened_side;
            told.origin = std::move(deed.origin);
            told.required = std::move(deed.required);
            told.referrer = std::move(deed.referrer);
            if (deed.url)
                told.address = deed.url->serialize();
            if (deed.message)
                told.message = message_to_wire(*deed.message, told.ports);
            say(1 - side, std::move(told));
            return;
        }
        std::shared_ptr<Agent::RemoteTasks> tasks = end.tasks.lock();
        if (!tasks || end.alive.expired()) {
            // No document there yet (the opened tab is still loading), or the
            // one there has gone: the next one takes it.
            end.waiting.push_back(std::move(deed));
            return;
        }
        hand_over(end, side, *tasks, std::move(deed));
        std::lock_guard<std::mutex> const task_lock(tasks->mutex);
        wake = tasks->wake;
    }
    if (wake)
        wake();
}

// The caller holds the link's lock.
void OpenerLink::hand_over(End& end, int side, Agent::RemoteTasks& tasks, Deed deed)
{
    std::lock_guard<std::mutex> const lock(tasks.mutex);
    tasks.tasks.push_back([link = shared_from_this(), side, realm = end.realm, alive = end.alive, deed = std::move(deed)] {
        // Run on that document's thread, while it lives.
        if (std::shared_ptr<bool> const living = alive.lock(); living && *living)
            carry_out(link, side, deed, *realm);
    });
}

// --- Its two windows in two processes ------------------------------------------------------------

std::shared_ptr<OpenerLink> make_opener_link_as(OpenerLinkState const& state)
{
    std::shared_ptr<OpenerLink> link = make_opener_link();
    link->name = state.name;
    link->opener_origin = state.opener_origin;
    link->opener_policy = static_cast<net::OpenerPolicy>(state.opener_policy);
    link->severed = state.severed;
    link->disowned = state.disowned;
    link->closed = state.closed;
    link->opener_gone = state.opener_gone;
    return link;
}

namespace {

// What a side's document says of itself when it has come.
WindowDeed there(OpenerLink const& link, int side)
{
    WindowDeed deed;
    deed.what = WindowDeed::What::There;
    deed.to_opened = side == OpenerLink::opened_side;
    if (side == OpenerLink::opener_side) {
        deed.origin = link.opener_origin;
        deed.policy = static_cast<std::uint8_t>(link.opener_policy);
    }
    return deed;
}

}

void opener_link_says(OpenerLink& link, bool opened, std::function<void(WindowDeed)> says)
{
    int const side = opened ? OpenerLink::opened_side : OpenerLink::opener_side;
    std::optional<WindowDeed> first;
    {
        std::lock_guard<std::mutex> const lock(link.mutex);
        link.ends[side].says = says;
        if (!link.ends[side].alive.expired())
            first = there(link, side); // (the page that opened it, which is there already)
    }
    if (first && says)
        says(std::move(*first));
}

void opener_link_side_is(OpenerLink& link, bool opened, bool away)
{
    int const side = opened ? OpenerLink::opened_side : OpenerLink::opener_side;
    std::deque<OpenerLink::Deed> waiting;
    {
        std::lock_guard<std::mutex> const lock(link.mutex);
        link.ends[side].away = away;
        if (away)
            waiting.swap(link.ends[side].waiting);
    }
    // (What was done to a window whose document had not come goes after it.)
    for (OpenerLink::Deed& deed : waiting)
        link.send(side, std::move(deed));
}

void opener_link_named(OpenerLink& link, OpenerLinkName name) { link.name = name; }

void opener_link_gone(OpenerLink const& link, bool& opened, bool& opener)
{
    opened = link.closed;
    opener = link.opener_gone;
}

void opener_link_cut(OpenerLink& link, bool severed, bool disowned)
{
    if (severed)
        link.severed = true;
    if (disowned)
        link.disowned = true;
}

void opener_link_takes(std::shared_ptr<OpenerLink> const& link, WindowDeed told)
{
    OpenerLink::Deed deed;
    deed.what = told.what;
    deed.origin = std::move(told.origin);
    deed.required = std::move(told.required);
    deed.message = message_from_wire(told.message);
    int const side = told.to_opened ? OpenerLink::opened_side : OpenerLink::opener_side;
    {
        // (It came here, so the page it is for is here.)
        std::lock_guard<std::mutex> const lock(link->mutex);
        link->ends[side].away = false;
    }
    if (told.what == WindowDeed::What::Message)
        link->send(side, std::move(deed));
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
        end.away = false;
        std::deque<Deed> waiting;
        waiting.swap(end.waiting);
        for (Deed& deed : waiting)
            hand_over(end, side, *in.agent.remote_tasks, std::move(deed));
        if (!waiting.empty()) {
            std::lock_guard<std::mutex> const task_lock(in.agent.remote_tasks->mutex);
            wake = in.agent.remote_tasks->wake;
        }
    }
    if (wake)
        wake();
    WindowDeed said;
    {
        std::lock_guard<std::mutex> const lock(mutex);
        said = there(*this, side);
    }
    say(side, std::move(said));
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

// The other window is taken to `url`, by a script of `here`.
void navigate_afar(Realm::Internals& here, OpenerLink& link, int side, net::Url const& url)
{
    OpenerLink::Deed deed;
    deed.what = WindowDeed::What::Navigate;
    deed.origin = here.origin_url.serialize_origin();
    deed.url = url;
    deed.referrer = referrer_for(here, url);
    link.send(side, std::move(deed));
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
    OpenerLink::Deed deed;
    deed.message = message;
    deed.required = std::move(required);
    deed.origin = sender_origin;
    link->send(side, std::move(deed));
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
    for (std::string_view const name : { "window", "self", "frames" })
        define_attribute(interpreter, *members, name, itself);
    // Of two tabs each window is its own top and parent. A frame's parent
    // is the window that holds it, which is here; its top is that window's.
    // The window that holds a frame, seen from the frame's page: its top is
    // the tab's page, and its parent that page too where it is not itself
    // the top (as far up as a page in a frame is told).
    define_attribute(interpreter, *members, "parent", [link, side](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& asking = internals_of(interp);
        if (!link->framed)
            return remote_window(asking, link, side);
        if (side == OpenerLink::opened_side) {
            Realm::Internals* const holder = link->ends[OpenerLink::opener_side].realm;
            return holder && !link->ends[OpenerLink::opener_side].alive.expired() ? js::Value::object(holder->in_world_of(asking).window_proxy()) : js::Value::null();
        }
        Realm::Internals const* page = &asking;
        while (page->parent_realm != nullptr)
            page = page->parent_realm;
        return remote_window(asking, page->hooks.embedder_top && page->hooks.embedder == link ? page->hooks.embedder_top : link, side);
    });
    define_attribute(interpreter, *members, "top", [link, side](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& asking = internals_of(interp);
        if (!link->framed)
            return remote_window(asking, link, side);
        if (side == OpenerLink::opened_side) {
            Realm::Internals* const holder = link->ends[OpenerLink::opener_side].realm;
            if (!holder || link->ends[OpenerLink::opener_side].alive.expired())
                return js::Value::null();
            return top_window(*holder, asking);
        }
        Realm::Internals const* page = &asking;
        while (page->parent_realm != nullptr)
            page = page->parent_realm;
        return remote_window(asking, page->hooks.embedder_top && page->hooks.embedder == link ? page->hooks.embedder_top : link, side);
    });
    define_attribute(interpreter, *members, "closed", [link, side](js::Interpreter&, js::Value const&, Args) -> Native {
        // The opened window is closed once its tab is gone; the opener's
        // window, as the opened one sees it, while it is severed.
        return js::Value::boolean((side == OpenerLink::opened_side ? link->closed.load() : link->opener_gone.load()) || link->severed.load());
    });
    define_attribute(interpreter, *members, "length", [](js::Interpreter&, js::Value const&, Args) -> Native {
        return js::Value::number(0);
    });
    define_attribute(interpreter, *members, "opener", [link, side](js::Interpreter& interp, js::Value const&, Args) -> Native {
        // The opened window's opener is this window. (A frame has none.)
        if (side == OpenerLink::opened_side && !link->framed && !link->severed.load() && !link->disowned.load())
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
            navigate_afar(here, *link, side, *url);
            return js::Value::undefined();
        });
    define_operation(interpreter, *members, "postMessage", 1, [link, side](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        return post_remote(interp, link, side, args);
    });
    define_operation(interpreter, *members, "close", 0, [link, side](js::Interpreter&, js::Value const&, Args) -> Native {
        // A script may close the window it opened (HTML §7.2.2.1 "script-closable").
        if (side == OpenerLink::opened_side && !link->framed && !link->closed.load()) {
            OpenerLink::Deed deed;
            deed.what = WindowDeed::What::Close;
            link->send(side, std::move(deed));
        }
        return js::Value::undefined();
    });
    define_operation(interpreter, *members, "focus", 0, [link, side](js::Interpreter&, js::Value const&, Args) -> Native {
        OpenerLink::Deed deed;
        deed.what = WindowDeed::What::Focus;
        link->send(side, std::move(deed));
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
        navigate_afar(here, *link, side, *url);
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
void ChildFrame::Away::end()
{
    if (std::shared_ptr<OpenerLink> const over = std::move(link))
        opened_window_closed(*over);
}

void opener_link_closes(OpenerLink& link, std::function<void(bool opened)> closes) { link.closes = std::move(closes); }

js::Object* frame_window(Realm::Internals& asking, ChildFrame const& child)
{
    if (child.away.link)
        return remote_window(asking, child.away.link, OpenerLink::opened_side).as_object();
    return child.realm->internals().in_world_of(asking).window_proxy();
}

js::Value top_window(Realm::Internals& of, Realm::Internals& asking)
{
    Realm::Internals* at = &of;
    while (at->parent_realm != nullptr)
        at = at->parent_realm;
    // (A page that is itself in another page's frame: the tab's page.)
    if (std::shared_ptr<OpenerLink> const& link = at->hooks.embedder_top ? at->hooks.embedder_top : at->hooks.embedder)
        return remote_window(asking, link, OpenerLink::opener_side);
    return js::Value::object(at->in_world_of(asking).window_proxy());
}

void attach_opener_links(Realm::Internals& in)
{
    // A page shown in another page's frame: this document is now the one
    // the window that holds the frame, and the tab's page, reach.
    for (std::shared_ptr<OpenerLink> const& link : { in.hooks.embedder, in.hooks.embedder_top }) {
        if (link)
            link->attach(OpenerLink::opened_side, in);
    }
    for (std::string const& origin : in.hooks.embedder_origins)
        in.ancestor_origins.push_back({ origin, 0 });
    for (std::shared_ptr<OpenerLink> const& link : in.hooks.opened) {
        if (!link)
            continue;
        {
            std::lock_guard<std::mutex> const lock(link->mutex);
            link->opener_origin = in.origin_url.serialize_origin();
            link->opener_policy = in.hooks.policy ? in.hooks.policy->opener_policy() : net::OpenerPolicy::UnsafeNone;
        }
        link->attach(OpenerLink::opener_side, in);
    }
    if (std::shared_ptr<OpenerLink> const& link = in.hooks.opener) {
        std::string const own = in.origin_url.serialize_origin();
        net::OpenerPolicy const policy = in.hooks.policy ? in.hooks.policy->opener_policy() : net::OpenerPolicy::UnsafeNone;
        bool cut = false;
        {
            std::lock_guard<std::mutex> const lock(link->mutex);
            bool const same = !link->opener_origin.empty() && link->opener_origin == own && own != "null";
            bool const popup_keeps_out = policy != net::OpenerPolicy::UnsafeNone;
            bool const opener_keeps_out = link->opener_policy == net::OpenerPolicy::SameOrigin;
            cut = !same && (popup_keeps_out || opener_keeps_out);
        }
        if (cut)
            link->sever();
        link->attach(OpenerLink::opened_side, in);
    }
}

void trace_remote_windows(Realm::Internals& in, js::Tracer& tracer)
{
    for (Realm::Internals::RemoteWindow const& kept : in.remote_windows)
        tracer.visit(kept.object);
}

}
