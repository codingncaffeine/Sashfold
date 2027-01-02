#include "bindings/Workers.h"

// Dedicated and shared workers (HTML §10.2). Three parts:
//
//   the link      what a worker and the document that started it share, and
//                 all they share: the messages each has posted the other in
//                 their serialized form, the worker's console lines and
//                 uncaught errors on their way to the document, and the flags
//                 that end the worker. Behind a lock, since the two sides may
//                 be on two threads.
//   the runtime   the worker's side: its policy, a document nothing shows,
//                 a Realm over it whose global object is the worker's scope,
//                 and its event loop — a turn at a time on the document's
//                 thread, or for its whole life on a thread of its own.
//   the handle    the document's side: the Worker object kept alive, the
//                 runtime when it runs on this thread, and the delivery of
//                 what the worker says.
//
// Nothing of one side's heap is ever reached from the other: a worker on a
// thread of its own differs from one on the document's thread only in who
// calls its loop.
//
// A worker may start workers of its own (nested workers): it is then the
// owner, its loop pumps theirs, and they end with it. A shared worker has
// one runtime and a handle in each document that connected to it: each
// connection is a `connect` event carrying a port, and what the worker has
// for its documents goes to every handle's link (WorkerLink::owners).

#include "bindings/Fetching.h"
#include "bindings/Internal.h"
#include "core/Ascii.h"
#include "js/Object.h"
#include "net/DataUrl.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>

#include "platform/ScriptThread.h"

namespace sashfold::bindings {

// A worker's thread: platform::ScriptThread, with the stack every thread
// that runs script gets.
using platform::ScriptThread;

// --- The link --------------------------------------------------------------------------------

struct WorkerLink {
    std::mutex mutex;
    std::condition_variable for_worker; // a message has come, or the end

    // To the worker.
    std::deque<std::shared_ptr<SerializedMessage const>> to_worker;
    // A shared worker's new connections: each a message whose one
    // transferred port its `connect` event carries.
    std::deque<std::shared_ptr<SerializedMessage const>> connects;
    bool terminated = false; // by the document: terminate(), or its unloading
    // One of the worker's ports has been sent a message by another agent's.
    bool poked = false;
    // The same, as the worker's engine polls it while a script runs.
    std::atomic<bool> stop { false };

    // To the document.
    struct Word {
        enum class Kind : std::uint8_t {
            Message, // `message`
            Error, // an exception nothing in the worker dealt with: `text` says it, `detail` where
            Console, // a console line: `text`, at the level `detail`
            Failed, // the worker's script could not be had: `text` says why
            Closed, // the worker has ended; its last word
        };
        Kind kind = Kind::Message;
        std::shared_ptr<SerializedMessage const> message;
        std::string text;
        std::string detail;
    };
    std::deque<Word> to_owner;
    // Wakes the document's host; a worker on the document's thread needs none.
    std::function<void()> wake_owner;
    // A shared worker's: the links of the SharedWorker objects connected to
    // it, which hear what it says in place of to_owner; and whether it has
    // ended, after which a new SharedWorker starts it anew.
    bool shared = false;
    std::vector<std::weak_ptr<WorkerLink>> owners;
    std::atomic<bool> over { false };

    void say(Word word)
    {
        if (shared)
            return say_to_owners(std::move(word));
        {
            std::lock_guard<std::mutex> const lock(mutex);
            to_owner.push_back(std::move(word));
        }
        if (wake_owner)
            wake_owner();
    }
    // A failure to start and the end reach every SharedWorker; a console
    // line or an uncaught error has no SharedWorker event (HTML §10.2.5):
    // it is said once, on the console of the first document still there.
    void say_to_owners(Word word)
    {
        if (word.kind == Word::Kind::Closed)
            over.store(true);
        std::vector<std::shared_ptr<WorkerLink>> listening;
        {
            std::lock_guard<std::mutex> const lock(mutex);
            std::erase_if(owners, [](std::weak_ptr<WorkerLink> const& owner) { return owner.expired(); });
            for (std::weak_ptr<WorkerLink> const& owner : owners) {
                if (std::shared_ptr<WorkerLink> link = owner.lock())
                    listening.push_back(std::move(link));
            }
        }
        if (word.kind == Word::Kind::Error)
            word = Word { Word::Kind::Console, nullptr, word.text + (word.detail.empty() ? std::string() : " (shared worker " + word.detail + ")"), "error" };
        bool const to_all = word.kind == Word::Kind::Failed || word.kind == Word::Kind::Closed;
        for (std::shared_ptr<WorkerLink> const& owner : listening) {
            owner->say(word);
            if (!to_all)
                break;
        }
    }
    void console(std::string_view level, std::string_view message)
    {
        say(Word { Word::Kind::Console, nullptr, std::string(message), std::string(level) });
    }
    void poke()
    {
        {
            std::lock_guard<std::mutex> const lock(mutex);
            poked = true;
        }
        for_worker.notify_all();
    }
    // Ends the worker from outside: nothing more is delivered to it, and the
    // script it is running is stopped.
    void end()
    {
        {
            std::lock_guard<std::mutex> const lock(mutex);
            terminated = true;
        }
        stop.store(true, std::memory_order_relaxed);
        for_worker.notify_all();
    }
};

// A shared worker as its documents' handles hold it: its link, and its
// runtime when it runs on its documents' thread. It ends when the last
// handle lets it go — when the last of its documents has unloaded.
struct SharedWorkerEntry {
    std::shared_ptr<WorkerLink> link;
    std::unique_ptr<WorkerRuntime> runtime;
    // The options it was started with, which every connection must match.
    bool module = false;
    std::string credentials;
    bool extended_lifetime = false;
    SharedWorkerEntry() = default;
    SharedWorkerEntry(SharedWorkerEntry const&) = delete;
    SharedWorkerEntry& operator=(SharedWorkerEntry const&) = delete;
    ~SharedWorkerEntry();
};

namespace {

bool shared_worker_over(SharedWorkerEntry const& entry)
{
    return entry.link->over.load() || entry.link->stop.load(std::memory_order_relaxed);
}

}

// --- The threads -----------------------------------------------------------------------------

struct WorkerThreads::Impl {
    mutable std::mutex mutex;
    std::function<void()> wake;
    struct Running {
        ScriptThread thread;
        std::shared_ptr<WorkerLink> link;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Running> running;
    std::unordered_map<std::string, std::weak_ptr<SharedWorkerEntry>> shared;

    // Joins the threads that have ended; the caller holds the lock.
    void reap()
    {
        for (auto it = running.begin(); it != running.end();) {
            if (it->done->load()) {
                it->thread.join();
                it = running.erase(it);
            } else {
                ++it;
            }
        }
    }
};

WorkerThreads::WorkerThreads()
    : m_impl(std::make_unique<Impl>())
{
}

WorkerThreads::~WorkerThreads()
{
    std::vector<Impl::Running> running;
    {
        std::lock_guard<std::mutex> const lock(m_impl->mutex);
        running.swap(m_impl->running);
    }
    for (Impl::Running& worker : running)
        worker.link->end();
    for (Impl::Running& worker : running)
        worker.thread.join();
}

void WorkerThreads::set_wake(std::function<void()> wake)
{
    std::lock_guard<std::mutex> const lock(m_impl->mutex);
    m_impl->wake = std::move(wake);
}

std::size_t WorkerThreads::running() const
{
    std::lock_guard<std::mutex> const lock(m_impl->mutex);
    std::size_t count = 0;
    for (Impl::Running const& worker : m_impl->running)
        count += worker.done->load() ? 0 : 1;
    return count;
}

void WorkerThreads::start(std::shared_ptr<WorkerLink> link, std::function<void()> body)
{
    std::lock_guard<std::mutex> const lock(m_impl->mutex);
    m_impl->reap();
    auto done = std::make_shared<std::atomic<bool>>(false);
    ScriptThread thread([body = std::move(body), done] {
        body();
        done->store(true);
    });
    m_impl->running.push_back(Impl::Running { std::move(thread), std::move(link), std::move(done) });
}

std::shared_ptr<SharedWorkerEntry> WorkerThreads::shared(std::string const& key) const
{
    std::lock_guard<std::mutex> const lock(m_impl->mutex);
    auto const found = m_impl->shared.find(key);
    return found == m_impl->shared.end() ? nullptr : found->second.lock();
}

std::shared_ptr<SharedWorkerEntry> WorkerThreads::adopt_shared(std::string const& key, std::shared_ptr<SharedWorkerEntry> made)
{
    std::lock_guard<std::mutex> const lock(m_impl->mutex);
    std::erase_if(m_impl->shared, [](auto const& entry) { return entry.second.expired(); });
    std::weak_ptr<SharedWorkerEntry>& slot = m_impl->shared[key];
    if (std::shared_ptr<SharedWorkerEntry> there = slot.lock(); there && !shared_worker_over(*there))
        return there;
    slot = made;
    return made;
}

void WorkerThreads::wake() const
{
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> const lock(m_impl->mutex);
        wake = m_impl->wake;
    }
    if (wake)
        wake();
}

// --- The runtime: the worker's side ----------------------------------------------------------

class WorkerRuntime {
public:
    // What the document hands over as it starts the worker: plain data and
    // hooks that are safe wherever the worker runs.
    struct Init {
        net::Url url;
        // The script's text when the document had it at hand — a blob: URL's
        // from its store, a data: URL's — and nothing to fetch.
        std::optional<std::string> source;
        // Why the worker cannot start, found by the document as it made it.
        std::optional<std::string> failure;
        std::string name;
        net::Url origin; // the origin the worker runs with: its owner's
        std::string agent_cluster; // the cluster it is in: its owner's, a SharedWorker's own
        // A copy of the owner's policy as it stood, reporting through the
        // link: its worker-src judges the script's fetch, and a worker made
        // from a blob: or a data: URL runs under it.
        std::optional<net::ContentSecurityPolicy> owner_policy;
        // fetch_resource, now, should_stop, js_heap_limit and user_agent;
        // with threads, worker_threads and worker_fetch, for its own workers.
        HostHooks hooks;
        bool module = false; // WorkerType "module"
        std::string credentials = "same-origin"; // RequestCredentials, a module script's fetch's
        bool extended_lifetime = false; // a SharedWorker's
        bool shared = false; // a SharedWorker's
    };

    WorkerRuntime(std::shared_ptr<WorkerLink> link, Init init)
        : m_link(std::move(link))
        , m_init(std::move(init))
    {
    }

    // A worker on the document's thread: one turn of its loop — its start
    // the first time — and whether anything ran.
    bool turn();
    // A worker on a thread of its own: its whole life.
    void live();

    bool started() const { return m_started; }
    bool shared() const { return m_init.shared; }
    bool module() const { return m_init.module; }
    bool over() const { return m_over; }
    // When its loop next has something to do, on its clock; none when only
    // a message can give it something.
    std::optional<double> next_due() const { return m_realm && !m_over ? m_realm->next_timer_due() : std::nullopt; }
    bool has_pending() const { return m_realm && !m_over && m_realm->has_pending_timers(); }

    // The scope's members.
    void post(std::shared_ptr<SerializedMessage const> message)
    {
        m_link->say(WorkerLink::Word { WorkerLink::Word::Kind::Message, std::move(message), {}, {} });
    }
    // close(): what is queued is dropped, and the script running now is the
    // last to run.
    void close() { m_over = true; }
    void report_error(std::string const& message, std::string_view where)
    {
        m_link->say(WorkerLink::Word { WorkerLink::Word::Kind::Error, nullptr, message, std::string(where) });
    }

private:
    void start();
    void fail(std::string why);
    void deliver(std::shared_ptr<SerializedMessage const> const& message);
    void connect(std::shared_ptr<SerializedMessage const> const& message);
    // The messages and connections that have come, delivered in that order.
    void deliver_all(std::deque<std::shared_ptr<SerializedMessage const>> const& messages,
        std::deque<std::shared_ptr<SerializedMessage const>> const& connects);
    // After a turn: a script the host stopped, or a heap over its ceiling,
    // runs nothing again.
    void look_for_the_end();
    // The realm goes, on the thread it was made on, and the document is told.
    void finish();

    std::shared_ptr<WorkerLink> m_link;
    Init m_init;
    // In this order, so that the realm ends first.
    std::unique_ptr<net::ContentSecurityPolicy> m_policy;
    std::unique_ptr<dom::Document> m_document;
    std::unique_ptr<Realm> m_realm;
    bool m_started = false;
    bool m_over = false;
    bool m_finished = false;
};

void WorkerRuntime::fail(std::string why)
{
    m_over = true;
    m_link->say(WorkerLink::Word { WorkerLink::Word::Kind::Failed, nullptr, std::move(why), {} });
}

void WorkerRuntime::start()
{
    m_started = true;
    std::string const address = m_init.url.serialize();
    if (m_init.failure)
        return fail(*m_init.failure);

    std::string source;
    net::Url url = m_init.url;
    auto policy = std::make_unique<net::ContentSecurityPolicy>(url);
    auto const report = [link = m_link](std::string_view message) { link->console("error", message); };
    if (m_init.source) {
        source = std::move(*m_init.source);
        // A worker made from a blob: or a data: URL has its owner's policy;
        // a data: one's embedder policy is a fresh container's (HTML §10.2.4).
        if (m_init.owner_policy) {
            *policy = *m_init.owner_policy;
            if (url.scheme == "data")
                policy->set_embedder_policy(net::EmbedderPolicy::UnsafeNone);
        }
        policy->set_reporter(report);
    } else {
        if (!m_init.hooks.fetch_resource)
            return fail("The worker script at '" + address + "' could not be fetched: this host fetches nothing.");
        net::ResourceRequest request;
        request.destination = "script";
        net::RequestGuard const guard = m_init.owner_policy ? m_init.owner_policy->guard(net::ResourceKind::Worker) : net::RequestGuard {};
        net::FetchResult const result = m_init.hooks.fetch_resource(url, request, guard);
        if (!result.response)
            return fail("The worker script at '" + address + "' failed to load: " + result.error);
        net::FetchResponse const& response = *result.response;
        if (response.status < 200 || response.status > 299)
            return fail("The worker script at '" + address + "' failed to load: HTTP " + std::to_string(response.status));
        // A redirect may not leave the owner's origin (the fetch is same-origin).
        if (response.left_origin || (response.redirected && response.final_url.serialize_origin() != m_init.url.serialize_origin()))
            return fail("The worker script at '" + address + "' was redirected to another origin.");
        // A worker's script is only ever a JavaScript MIME type (HTML §10.2.4).
        std::string const* const type = net::find_header(response.headers, "Content-Type");
        std::string const essence = type ? mime_essence(*type) : std::string();
        if (!is_javascript_type(essence))
            return fail("The worker script at '" + address + "' was not run: its MIME type ('" + essence + "') is not a JavaScript one.");
        source.assign(response.body.begin(), response.body.end());
        if (response.redirected)
            url = response.final_url;
        // The worker's own policy is what its response carries.
        policy = std::make_unique<net::ContentSecurityPolicy>(url);
        policy->set_reporter(report);
        for (net::Header const& header : response.headers) {
            if (ascii_ci_equals(header.name, "content-security-policy"))
                policy->add_header(header.value, false);
            else if (ascii_ci_equals(header.name, "content-security-policy-report-only"))
                policy->add_header(header.value, true);
        }
        policy->set_cross_origin_policies(response.headers);
    }

    m_policy = std::move(policy);
    m_document = std::make_unique<dom::Document>();
    HostHooks hooks = m_init.hooks;
    hooks.policy = m_policy.get();
    // A worker of an isolated owner is isolated when it has an embedder policy of its own.
    hooks.cross_origin_isolated = m_init.hooks.cross_origin_isolated && m_policy->embedder_policy() != net::EmbedderPolicy::UnsafeNone;
    hooks.console = [link = m_link](std::string_view level, std::string_view message) { link->console(level, message); };
    m_realm = std::make_unique<Realm>(Realm::WorkerScope { this, m_init.name, m_init.origin, m_init.agent_cluster }, *m_document, url, std::move(hooks));
    // A worker on a thread of its own sleeps between turns: a message for
    // one of its ports, from another agent's, wakes it.
    if (m_link->wake_owner)
        m_realm->internals().agent.set_wake_loop([link = m_link] { link->poke(); });
    // A script that does not parse, or a module graph that cannot be had,
    // is the worker's failure to start: a plain error event at its Worker
    // (HTML §10.2.4 "run a worker"). What it throws once running is an
    // ErrorEvent (report_error).
    m_realm->internals().worker_starting = true;
    std::optional<std::string> failure;
    if (m_init.module) {
        failure = m_realm->run_module(source, url.serialize());
    } else {
        js::Outcome const outcome = m_realm->run(source, url.serialize());
        if (!outcome.ok && outcome.parse_failed)
            failure = m_realm->interpreter().describe(outcome.value);
    }
    m_realm->internals().worker_starting = false;
    show_offscreen_canvases(m_realm->internals());
    if (failure && !m_over)
        return fail("The worker script at '" + address + "' could not be run: " + *failure);
    look_for_the_end();
}

void WorkerRuntime::deliver(std::shared_ptr<SerializedMessage const> const& message)
{
    Realm::Internals& in = m_realm->internals();
    Realm::Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    js::Interpreter::Roots const roots(in.interpreter);
    js::Object* const scope = in.window_proxy();
    std::optional<Deserialized> const received = structured_deserialize(in, *message);
    if (!received) {
        deliver_message_error(in, scope, "", js::Value::null());
        return;
    }
    deliver_message(in, scope, received->value, "", js::Value::null(), received->transferred);
}

// A connection (HTML §10.2.6.4 step 12): a `connect` MessageEvent at the
// scope whose data is the empty string and whose source and one port are the
// port entangled with the SharedWorker's.
void WorkerRuntime::connect(std::shared_ptr<SerializedMessage const> const& message)
{
    Realm::Internals& in = m_realm->internals();
    Realm::Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    js::Interpreter::Roots const roots(in.interpreter);
    js::Object* const scope = in.window_proxy();
    std::optional<Deserialized> const received = structured_deserialize(in, *message);
    if (!received || received->transferred.empty())
        return;
    deliver_message(in, scope, in.string(""), "", received->transferred[0], received->transferred, std::nullopt, "connect");
}

void WorkerRuntime::deliver_all(std::deque<std::shared_ptr<SerializedMessage const>> const& messages,
    std::deque<std::shared_ptr<SerializedMessage const>> const& connects)
{
    for (std::shared_ptr<SerializedMessage const> const& message : connects) {
        if (m_over)
            return;
        connect(message);
        look_for_the_end();
    }
    for (std::shared_ptr<SerializedMessage const> const& message : messages) {
        if (m_over)
            return;
        deliver(message);
        look_for_the_end();
    }
}

void WorkerRuntime::look_for_the_end()
{
    if (m_over || !m_realm)
        return;
    js::Interpreter& interpreter = m_realm->interpreter();
    if (interpreter.terminated() || interpreter.out_of_memory())
        m_over = true;
}

void WorkerRuntime::finish()
{
    if (m_finished)
        return;
    m_finished = true;
    m_realm.reset();
    m_document.reset();
    m_policy.reset();
    m_link->say(WorkerLink::Word { WorkerLink::Word::Kind::Closed, nullptr, {}, {} });
}

bool WorkerRuntime::turn()
{
    if (m_finished)
        return false;
    bool ran = false;
    if (!m_started) {
        start();
        ran = true;
    }
    if (!m_over) {
        std::deque<std::shared_ptr<SerializedMessage const>> messages;
        std::deque<std::shared_ptr<SerializedMessage const>> connects;
        {
            std::lock_guard<std::mutex> const lock(m_link->mutex);
            messages.swap(m_link->to_worker);
            connects.swap(m_link->connects);
        }
        if (!messages.empty() || !connects.empty()) {
            deliver_all(messages, connects);
            ran = true;
        }
    }
    if (!m_over) {
        ran = m_realm->run_pending() || ran;
        look_for_the_end();
    }
    if (m_over)
        finish();
    return ran;
}

void WorkerRuntime::live()
{
    start();
    while (!m_over) {
        std::deque<std::shared_ptr<SerializedMessage const>> messages;
        std::deque<std::shared_ptr<SerializedMessage const>> connects;
        {
            std::unique_lock<std::mutex> lock(m_link->mutex);
            auto const wanted = [this] {
                return m_link->terminated || m_link->poked || !m_link->to_worker.empty() || !m_link->connects.empty();
            };
            if (!wanted()) {
                std::optional<double> const due = m_realm->next_timer_due();
                if (!due) {
                    m_link->for_worker.wait(lock, wanted);
                } else {
                    // A timer that is always due — setInterval(f, 0) — is not
                    // let spin the thread: a turn a millisecond at the most.
                    double const wait_ms = std::max(1.0, *due - m_realm->internals().now());
                    m_link->for_worker.wait_for(lock, std::chrono::duration<double, std::milli>(wait_ms), wanted);
                }
            }
            if (m_link->terminated)
                break;
            m_link->poked = false;
            messages.swap(m_link->to_worker);
            connects.swap(m_link->connects);
        }
        deliver_all(messages, connects);
        if (!m_over) {
            m_realm->run_pending();
            look_for_the_end();
        }
    }
    finish();
}

bool worker_closing(Realm::Internals const& in)
{
    return in.worker != nullptr && in.worker->over();
}

void worker_report_error(Realm::Internals& in, std::string const& message, std::string_view where)
{
    if (in.worker != nullptr)
        in.worker->report_error(message, where);
}

// --- The handle: the document's side ---------------------------------------------------------

SharedWorkerEntry::~SharedWorkerEntry()
{
    link->end();
}

// A Worker (HTML §10.2.6.3) or a SharedWorker (§10.2.6.4), an EventTarget;
// its worker's handle, until the worker has ended or the document has let it go.
class WorkerObject : public EventTargetObject {
public:
    explicit WorkerObject(js::Object* prototype)
        : EventTargetObject(prototype)
    {
    }
    WorkerHandle* handle = nullptr;
};

class SharedWorkerObject final : public WorkerObject {
public:
    explicit SharedWorkerObject(js::Object* prototype)
        : WorkerObject(prototype)
    {
    }
    js::Object* port = nullptr; // `port`: this side of the connection
    void trace(js::Tracer& tracer) override
    {
        WorkerObject::trace(tracer);
        tracer.visit(port);
    }
};

struct WorkerHandle {
    WorkerHandle(Realm::Internals& the_owner, std::shared_ptr<WorkerLink> the_link, WorkerObject& the_object)
        : owner(the_owner)
        , link(std::move(the_link))
        , object(the_owner.interpreter.heap(), js::Value::object(&the_object))
    {
        the_object.handle = this;
        owner.agent.worker_handles.push_back(this);
    }
    ~WorkerHandle()
    {
        link->end();
        if (object.value().is_object())
            static_cast<WorkerObject*>(object.value().as_object())->handle = nullptr;
        std::erase(owner.agent.worker_handles, this);
    }
    WorkerHandle(WorkerHandle const&) = delete;
    WorkerHandle& operator=(WorkerHandle const&) = delete;

    // terminate(), and the document unloading: the worker is told to end, and
    // nothing it said or says is delivered any more. A shared worker is only
    // let go of: it ends when no document holds it.
    void terminate()
    {
        terminated = true;
        ended = true;
        link->end();
    }
    // The loop's turn: whether anything ran.
    bool pump();
    void hear(WorkerLink::Word const& word);

    // The worker's runtime when it runs on this thread, and the link its
    // messages go in by.
    WorkerRuntime* runtime_here() const
    {
        if (runtime)
            return runtime.get();
        return shared ? shared->runtime.get() : nullptr;
    }
    WorkerLink& worker_link() const { return shared ? *shared->link : *link; }

    Realm::Internals& owner; // the realm of the document that started it
    std::shared_ptr<WorkerLink> link;
    // The Worker, alive for as long as its worker may have something for it.
    js::Persistent object;
    // The worker itself, when it runs on this thread.
    std::unique_ptr<WorkerRuntime> runtime;
    // The shared worker this SharedWorker is connected to.
    std::shared_ptr<SharedWorkerEntry> shared;
    bool terminated = false;
    bool ended = false; // nothing more will come of it: the next sweep lets it go
};

void WorkerHandleDeleter::operator()(WorkerHandle* handle) const
{
    delete handle;
}

void WorkerHandle::hear(WorkerLink::Word const& word)
{
    using Kind = WorkerLink::Word::Kind;
    js::Interpreter& interpreter = owner.interpreter;
    js::Interpreter::RealmScope const inside(interpreter, owner.realm_record);
    js::Interpreter::Roots const roots(interpreter);
    js::Object* const target = object.value().as_object();
    switch (word.kind) {
    case Kind::Message: {
        std::optional<Deserialized> const received = structured_deserialize(owner, *word.message);
        if (!received) {
            deliver_message_error(owner, target, "", js::Value::null());
            return;
        }
        deliver_message(owner, target, received->value, "", js::Value::null(), received->transferred);
        return;
    }
    case Kind::Error: {
        // The worker's exception as an ErrorEvent at its Worker; one nothing
        // cancels there is the document's console's to say.
        EventObject* const event = owner.new_event("ErrorEvent", "error", false, true);
        interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        event->message = word.text;
        event->filename = word.detail;
        if (owner.dispatch(*event, target))
            owner.console("error", word.text + (word.detail.empty() ? std::string() : " (worker " + word.detail + ")"));
        return;
    }
    case Kind::Console:
        owner.console(word.detail, word.text);
        return;
    case Kind::Failed: {
        owner.console("error", word.text);
        EventObject* const event = owner.new_event("Event", "error", false, false);
        interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        owner.dispatch(*event, target);
        return;
    }
    case Kind::Closed:
        ended = true;
        return;
    }
}

bool WorkerHandle::pump()
{
    bool ran = false;
    if (WorkerRuntime* const here = runtime_here(); here != nullptr && !terminated)
        ran = here->turn();
    std::deque<WorkerLink::Word> words;
    {
        std::lock_guard<std::mutex> const lock(link->mutex);
        words.swap(link->to_owner);
    }
    for (WorkerLink::Word const& word : words) {
        if (terminated)
            break;
        hear(word);
        ran = true;
    }
    return ran;
}

bool pump_workers(Agent& agent)
{
    bool ran = false;
    // A copy: what is delivered may start workers, and end them.
    std::vector<WorkerHandle*> const handles = agent.worker_handles;
    auto const alive = [&agent](WorkerHandle const* handle) {
        return std::find(agent.worker_handles.begin(), agent.worker_handles.end(), handle) != agent.worker_handles.end();
    };
    for (WorkerHandle* const handle : handles) {
        if (alive(handle))
            ran = handle->pump() || ran;
    }
    // The sweep: a worker that has ended, its last word delivered, is let go
    // of by the realm that held it — and its Worker with it, if no script
    // holds that.
    for (WorkerHandle* const handle : handles) {
        if (!alive(handle) || !handle->ended)
            continue;
        std::vector<WorkerHandlePtr>& held = handle->owner.workers;
        std::erase_if(held, [handle](WorkerHandlePtr const& entry) { return entry.get() == handle; });
    }
    return ran;
}

namespace {

// Whether a handle has something for the loop's next turn, now.
bool due_now(WorkerHandle const& handle)
{
    if (handle.ended)
        return true; // the sweep
    {
        std::lock_guard<std::mutex> const lock(handle.link->mutex);
        if (!handle.link->to_owner.empty())
            return true;
    }
    WorkerRuntime const* const here = handle.runtime_here();
    if (here == nullptr || handle.terminated)
        return false;
    if (!here->started())
        return true;
    WorkerLink& in = handle.worker_link();
    std::lock_guard<std::mutex> const lock(in.mutex);
    return !in.to_worker.empty() || !in.connects.empty();
}

}

std::optional<double> workers_next_due(Agent const& agent, double now)
{
    std::optional<double> due;
    for (WorkerHandle const* const handle : agent.worker_handles) {
        if (due_now(*handle))
            return now;
        WorkerRuntime const* const here = handle->runtime_here();
        if (here == nullptr || handle->terminated)
            continue;
        std::optional<double> const own = here->next_due();
        if (own && (!due || *own < *due))
            due = own;
    }
    return due;
}

bool workers_pending(Agent const& agent)
{
    for (WorkerHandle const* const handle : agent.worker_handles) {
        if (due_now(*handle))
            return true;
        WorkerRuntime const* const here = handle->runtime_here();
        if (here != nullptr && !handle->terminated && here->has_pending())
            return true;
    }
    return false;
}

void terminate_workers(Realm::Internals& in)
{
    for (WorkerHandlePtr const& handle : in.workers)
        handle->terminate();
}

// --- Worker and SharedWorker, for a window and a worker --------------------------------------

namespace {

std::optional<WorkerObject*> this_worker(js::Interpreter& interp, js::Value const& this_value)
{
    if (this_value.is_object()) {
        if (auto* worker = dynamic_cast<WorkerObject*>(this_value.as_object()); worker != nullptr && dynamic_cast<SharedWorkerObject*>(worker) == nullptr)
            return worker;
    }
    return interp.throw_type_error("Illegal invocation");
}

// What a Worker and a SharedWorker constructor share (HTML §10.2.6.3 and
// §10.2.6.4): the options read, the URL parsed and judged, and the worker's
// Init made from its owner, with the link it will speak through. A script
// that cannot be had is not thrown here but said by the worker's error event.
struct Prepared {
    WorkerRuntime::Init init;
    std::shared_ptr<WorkerLink> link;
    WorkerThreads* threads = nullptr;
    std::string address;
};

std::optional<Prepared> prepare_worker(js::Interpreter& interp, Args args, std::string_view interface, bool shared)
{
    Realm::Internals& internals = internals_of(interp);
    std::string const failed_to = "Failed to construct '" + std::string(interface) + "': ";
    if (args.empty()) {
        interp.throw_type_error(failed_to + "1 argument required, but only 0 present.");
        return std::nullopt;
    }
    std::optional<std::string> const text = internals.to_utf8(args[0]);
    if (!text)
        return std::nullopt;
    // WorkerOptions: the type, classic or module, the credentials of a
    // module's fetch, and the name; a SharedWorker's second argument may be
    // the name alone.
    std::string name;
    bool module = false;
    std::string credentials = "same-origin";
    bool extended_lifetime = false;
    js::Value const options = js::argument(args, 1);
    // (DOMString or WorkerOptions): null and undefined are the dictionary's.
    if (shared && !options.is_nullish() && !options.is_object()) {
        std::optional<std::string> name_text = internals.to_utf8(options);
        if (!name_text)
            return std::nullopt;
        name = std::move(*name_text);
    } else if (options.is_object()) {
        std::optional<js::Value> const type = interp.get(options, "type");
        if (!type)
            return std::nullopt;
        if (!type->is_undefined()) {
            std::optional<std::string> const type_text = internals.to_utf8(*type);
            if (!type_text)
                return std::nullopt;
            if (*type_text != "classic" && *type_text != "module") {
                interp.throw_type_error(failed_to + "The provided value '" + *type_text + "' is not a valid enum value of type WorkerType.");
                return std::nullopt;
            }
            module = *type_text == "module";
        }
        std::optional<js::Value> const credentials_value = interp.get(options, "credentials");
        if (!credentials_value)
            return std::nullopt;
        if (!credentials_value->is_undefined()) {
            std::optional<std::string> credentials_text = internals.to_utf8(*credentials_value);
            if (!credentials_text)
                return std::nullopt;
            if (*credentials_text != "omit" && *credentials_text != "same-origin" && *credentials_text != "include") {
                interp.throw_type_error(failed_to + "The provided value '" + *credentials_text
                    + "' is not a valid enum value of type RequestCredentials.");
                return std::nullopt;
            }
            credentials = std::move(*credentials_text);
        }
        // SharedWorkerOptions' extendedLifetime: the worker may outlive its
        // last document for a while; only compared here, as the options are.
        if (shared) {
            std::optional<js::Value> const extended = interp.get(options, "extendedLifetime");
            if (!extended)
                return std::nullopt;
            extended_lifetime = interp.to_boolean(*extended);
        }
        std::optional<js::Value> const name_value = interp.get(options, "name");
        if (!name_value)
            return std::nullopt;
        if (!name_value->is_undefined()) {
            std::optional<std::string> name_text = internals.to_utf8(*name_value);
            if (!name_text)
                return std::nullopt;
            name = std::move(*name_text);
        }
    } else if (!options.is_nullish()) {
        interp.throw_type_error(failed_to + "The provided value is not of type 'WorkerOptions'.");
        return std::nullopt;
    }
    std::optional<net::Url> const url = net::parse_url(*text, &internals.base_url());
    if (!url) {
        internals.throw_dom_exception("SyntaxError", failed_to + "'" + *text + "' is not a valid URL.");
        return std::nullopt;
    }

    Prepared prepared;
    WorkerRuntime::Init& init = prepared.init;
    init.url = *url;
    init.name = std::move(name);
    init.module = module;
    init.credentials = credentials;
    init.extended_lifetime = extended_lifetime;
    init.shared = shared;
    init.origin = url->scheme == "data" ? *url : internals.origin_url;
    // (A SharedWorker's agent is in a cluster of its own, HTML §8.1.2.)
    static std::atomic<std::uint64_t> last_shared { 0 };
    init.agent_cluster = shared ? "shared worker " + std::to_string(++last_shared) : agent_cluster_of(internals);
    std::string const address = url->serialize();
    prepared.address = address;
    if (url->scheme == "blob") {
        auto const entry = blob_for(internals, url->serialize(true));
        if (entry)
            init.source = std::string(entry->bytes.begin(), entry->bytes.end());
        else
            init.failure = "The worker script at '" + address + "' failed to load: the blob: URL names nothing.";
    } else if (url->scheme == "data") {
        std::optional<net::DataUrlPayload> const payload = net::parse_data_url(*url);
        if (payload)
            init.source = std::string(payload->bytes.begin(), payload->bytes.end());
        else
            init.failure = "The worker script at '" + address + "' failed to load: not a data: URL.";
    } else {
        // A worker's script is fetched in same-origin mode (HTML §10.2.4
        // "fetch a classic worker script"): one of another origin, or of a
        // scheme nothing fetches, is a network error, which the worker's
        // error event says. A local page may name a local script.
        std::string const own = internals.origin_url.serialize_origin();
        bool const local = url->scheme == "file" && internals.origin_url.scheme == "file";
        // (An extension's page may name one of a site it was let into.)
        bool const granted = internals.hooks.extension_host_access && internals.hooks.extension_host_access(*url);
        if (!local && !granted && (own == "null" || url->serialize_origin() != own))
            init.failure = "The worker script at '" + address + "' was not loaded: it is not of the origin '" + own + "'.";
    }

    auto link = std::make_shared<WorkerLink>();
    link->shared = shared;
    // The owner's policy as it stands, the <meta> ones adopted: its
    // worker-src judges the script here and now when there is nothing
    // to fetch, and on the way when there is.
    internals.adopt_meta_policies();
    if (internals.hooks.policy != nullptr) {
        if (init.source && !init.failure) {
            net::RequestGuard const guard = internals.request_guard(net::ResourceKind::Worker);
            if (guard.refusal) {
                if (std::optional<std::string> const refused = guard.refusal(*url, false))
                    init.failure = *refused;
            }
        }
        init.owner_policy = *internals.hooks.policy;
        init.owner_policy->set_reporter([link](std::string_view message) { link->console("error", message); });
    }

    WorkerThreads* const threads = internals.hooks.worker_fetch ? internals.hooks.worker_threads : nullptr;
    prepared.threads = threads;
    init.hooks.user_agent = internals.hooks.user_agent;
    init.hooks.preflights = internals.hooks.preflights;
    init.hooks.cross_origin_isolated = internals.hooks.cross_origin_isolated;
    init.hooks.js_heap_limit = internals.hooks.js_heap_limit;
    init.hooks.storage_partition = internals.hooks.storage_partition + storage_within(internals);
    // The worker's indexedDB is its owner's origin's storage, which
    // is safe on any thread.
    if (std::shared_ptr<idb::Databases> databases = indexeddb_databases(internals))
        init.hooks.indexed_db = [databases](std::string const&) { return databases; };
    // And so are its origin's own files.
    if (std::shared_ptr<fs::Storage> files = file_storage(internals))
        init.hooks.file_storage = [files](std::string const&) { return files; };
    // An extension's worker reads what its page may of the sites the
    // extension was given (the store it asks is safe on any thread).
    init.hooks.extension_host_access = internals.hooks.extension_host_access;
    if (threads != nullptr) {
        init.hooks.fetch_resource = internals.hooks.worker_fetch;
        // Its own workers get threads of their own too.
        init.hooks.worker_threads = threads;
        init.hooks.worker_fetch = internals.hooks.worker_fetch;
        init.hooks.open_websocket = internals.hooks.worker_websocket;
        init.hooks.worker_websocket = internals.hooks.worker_websocket;
        init.hooks.now = [] { return coarse_clock_ms(); };
        init.hooks.should_stop = [link] { return link->stop.load(std::memory_order_relaxed); };
        // A port of this document's entangled with one of a worker's is
        // sent its messages from that worker's thread, and a database the
        // worker holds open hands this document's connections their tasks
        // from there too. A worker's own loop is woken by its link.
        if (!internals.agent.wake_loop)
            internals.agent.set_wake_loop([threads] { threads->wake(); });
        link->wake_owner = internals.agent.wake_loop;
    } else {
        init.hooks.fetch_resource = internals.hooks.fetch_resource;
        init.hooks.open_websocket = internals.hooks.open_websocket;
        init.hooks.now = internals.hooks.now;
        init.hooks.should_stop = [link, inner = internals.hooks.should_stop] {
            return link->stop.load(std::memory_order_relaxed) || (inner && inner());
        };
    }
    prepared.link = std::move(link);
    return prepared;
}

}

void install_workers(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* const worker = define_interface(in, "Worker", in.prototype("EventTarget"),
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<Prepared> prepared = prepare_worker(interp, args, "Worker", false);
            if (!prepared)
                return std::nullopt;
            auto* const object = interp.heap().allocate<WorkerObject>(internals.prototype("Worker"));
            WorkerHandlePtr handle(new WorkerHandle(internals, prepared->link, *object));
            internals.trace("worker started: " + prepared->address);
            if (prepared->threads != nullptr) {
                prepared->threads->start(prepared->link, [link = prepared->link, init = std::move(prepared->init)]() mutable {
                    WorkerRuntime runtime(link, std::move(init));
                    runtime.live();
                });
            } else {
                handle->runtime = std::make_unique<WorkerRuntime>(prepared->link, std::move(prepared->init));
            }
            internals.workers.push_back(std::move(handle));
            return js::Value::object(object);
        },
        1);

    define_operation(interpreter, *worker, "postMessage", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<WorkerObject*> const found = this_worker(interp, this_value);
        if (!found)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        js::Interpreter::Roots const roots(interp);
        interp.root(this_value);
        std::optional<std::vector<js::Value>> const transfer = transfer_or_options(internals, js::argument(args, 1));
        if (!transfer)
            return std::nullopt;
        // Serialized here and now, whether or not anything will receive it,
        // in the form another agent may hold: a port it transfers becomes the
        // end of a channel.
        std::shared_ptr<SerializedMessage const> const message
            = structured_serialize_for_another_agent(internals, js::argument(args, 0), *transfer);
        if (!message)
            return std::nullopt;
        WorkerHandle* const handle = (*found)->handle;
        if (handle == nullptr || handle->terminated)
            return js::Value::undefined();
        {
            std::lock_guard<std::mutex> const lock(handle->link->mutex);
            handle->link->to_worker.push_back(message);
        }
        handle->link->for_worker.notify_all();
        return js::Value::undefined();
    });
    define_operation(interpreter, *worker, "terminate", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<WorkerObject*> const found = this_worker(interp, this_value);
        if (!found)
            return std::nullopt;
        if (WorkerHandle* const handle = (*found)->handle) {
            internals_of(interp).trace("worker terminated");
            handle->terminate();
        }
        return js::Value::undefined();
    });
    static constexpr std::string_view worker_events[] = { "message", "messageerror", "error" };
    define_event_handlers(in, *worker, worker_events);

    // SharedWorker (HTML §10.2.6.4), a window's alone: the worker of this
    // storage partition, origin, URL and name if one runs, else a new one;
    // either way a new connection, a port pair whose other end the worker's
    // `connect` event carries.
    if (in.worker != nullptr)
        return;
    js::Object* const shared_worker = define_interface(in, "SharedWorker", in.prototype("EventTarget"),
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<Prepared> prepared = prepare_worker(interp, args, "SharedWorker", true);
            if (!prepared)
                return std::nullopt;
            js::Interpreter::Roots const roots(interp);
            // The connection: this side's port, and the other's as a message
            // another agent may hold.
            auto* const near_port = interp.heap().allocate<MessagePortObject>(internals.prototype("MessagePort"), *internals.realm_record);
            interp.root(js::Value::object(near_port));
            auto* const far_port = interp.heap().allocate<MessagePortObject>(internals.prototype("MessagePort"), *internals.realm_record);
            interp.root(js::Value::object(far_port));
            near_port->entangled = far_port;
            far_port->entangled = near_port;
            js::Value const transfer[1] = { js::Value::object(far_port) };
            std::shared_ptr<SerializedMessage const> const connection
                = structured_serialize_for_another_agent(internals, js::Value::undefined(), transfer);
            if (!connection)
                return std::nullopt;

            std::string const key = internals.hooks.storage_partition + storage_within(internals) + "\n" + internals.origin_url.serialize_origin() + "\n"
                + prepared->init.url.serialize() + "\n" + prepared->init.name;
            WorkerThreads* const threads = prepared->threads;
            std::shared_ptr<SharedWorkerEntry> entry = threads != nullptr ? threads->shared(key) : nullptr;
            if (threads == nullptr) {
                auto const found = internals.agent.shared_workers.find(key);
                if (found != internals.agent.shared_workers.end())
                    entry = found->second.lock();
            }
            if (entry && shared_worker_over(*entry))
                entry = nullptr;
            bool const module = prepared->init.module;
            std::string const credentials = prepared->init.credentials;
            bool const extended_lifetime = prepared->init.extended_lifetime;
            if (!entry) {
                auto made = std::make_shared<SharedWorkerEntry>();
                made->link = prepared->link;
                made->module = module;
                made->credentials = credentials;
                made->extended_lifetime = extended_lifetime;
                if (threads != nullptr) {
                    entry = threads->adopt_shared(key, made);
                    if (entry == made) {
                        internals.trace("shared worker started: " + prepared->address);
                        threads->start(made->link, [link = made->link, init = std::move(prepared->init)]() mutable {
                            WorkerRuntime runtime(link, std::move(init));
                            runtime.live();
                        });
                    }
                } else {
                    made->runtime = std::make_unique<WorkerRuntime>(made->link, std::move(prepared->init));
                    std::erase_if(internals.agent.shared_workers, [](auto const& kept) { return kept.second.expired(); });
                    internals.agent.shared_workers[key] = made;
                    entry = std::move(made);
                }
            }

            // This SharedWorker's own link: what the worker says reaches it.
            auto mine = std::make_shared<WorkerLink>();
            mine->wake_owner = threads != nullptr ? internals.agent.wake_loop : nullptr;
            auto* const object = interp.heap().allocate<SharedWorkerObject>(internals.prototype("SharedWorker"));
            object->port = near_port;
            WorkerHandlePtr handle(new WorkerHandle(internals, mine, *object));
            handle->shared = entry;
            if (entry->module != module || entry->credentials != credentials || entry->extended_lifetime != extended_lifetime) {
                // The running worker was started with another type or other
                // credentials: an error event, and no connection (§10.2.6.4
                // step 11.3).
                mine->say(WorkerLink::Word { WorkerLink::Word::Kind::Failed, nullptr,
                    "The shared worker at '" + prepared->address + "' is running as a " + (entry->module ? "module" : "classic")
                        + " worker with credentials '" + entry->credentials + "', not as this one asks.", {} });
            } else {
                {
                    std::lock_guard<std::mutex> const lock(entry->link->mutex);
                    entry->link->owners.push_back(mine);
                    entry->link->connects.push_back(connection);
                }
                entry->link->for_worker.notify_all();
            }
            internals.workers.push_back(std::move(handle));
            return js::Value::object(object);
        },
        1);
    define_getter(in, *shared_worker, "port", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const object = this_value.is_object() ? dynamic_cast<SharedWorkerObject*>(this_value.as_object()) : nullptr;
        if (object == nullptr)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::object(object->port);
    });
    static constexpr std::string_view shared_worker_events[] = { "error" };
    define_event_handlers(in, *shared_worker, shared_worker_events);
}

// --- The worker's scope ----------------------------------------------------------------------

namespace {

// The names the window's installers give a global object that a worker's
// scope has too, as they are: the events, the timers, the encoders, fetch
// and XMLHttpRequest, messaging between ports and channels, URLs, sockets,
// the performance timeline, Web Crypto. Every other one is taken out, and
// the scope's own members put in.
constexpr std::string_view shared_names[] = {
    "EventTarget", "Event", "CustomEvent", "ProgressEvent", "MessageEvent", "ErrorEvent",
    "origin", "isSecureContext", "crossOriginIsolated",
    "setTimeout", "setInterval", "clearTimeout", "clearInterval", "queueMicrotask", "reportError",
    "atob", "btoa", "structuredClone", "performance", "crypto",
    "DOMException", "URL", "URLSearchParams",
    "TextEncoder", "TextDecoder", "Blob", "File",
    "Headers", "FormData", "Request", "Response", "fetch",
    "XMLHttpRequestEventTarget", "XMLHttpRequestUpload", "XMLHttpRequest",
    "AbortSignal", "AbortController", "MessagePort", "MessageChannel", "Origin",
    "ReadableStream", "ReadableStreamDefaultReader", "ReadableStreamBYOBReader", "ReadableStreamDefaultController",
    "ReadableByteStreamController", "ReadableStreamBYOBRequest", "WritableStream", "WritableStreamDefaultWriter",
    "WritableStreamDefaultController", "TransformStream", "TransformStreamDefaultController",
    "ByteLengthQueuingStrategy", "CountQueuingStrategy", "TextEncoderStream", "TextDecoderStream",
    "WebSocket", "CloseEvent", "BroadcastChannel", "FileReader", "Crypto", "SubtleCrypto", "CryptoKey",
    "PerformanceEntry", "PerformanceMark", "PerformanceMeasure", "PerformanceObserver", "PerformanceObserverEntryList",
    "PerformanceResourceTiming", "Worker", "StorageManager",
};

// An accessor of one prototype given to another with its getter alone: what
// a worker's location and navigator show is what a URL and a window's
// navigator do, read-only. The getter is defined anew on the other
// prototype from the member as it was before its receiver check, so that
// it answers for the other interface's objects (WebIDL §3.7.6).
void share_getter(js::Interpreter& interpreter, js::Object& from, js::Object& to, std::string_view name)
{
    js::PropertyKey const key = interpreter.key(name);
    // A getter still a description is given as the description: its guard
    // works out the interface from the prototype it is defined on.
    if (js::PropertyRef const described = from.peek_own(key); described != nullptr && described->lazy && described->accessor) {
        if (described->lazy_get != nullptr)
            to.put_lazy_accessor(key, described->lazy_get, nullptr, *interpreter.current_realm(), js::Enumerable | js::Configurable);
        return;
    }
    std::optional<js::PropertyDescriptor> const found = from.get_own_property(key);
    if (!found || !found->get || *found->get == nullptr)
        return;
    auto* const getter = dynamic_cast<js::NativeFunction*>(*found->get);
    if (getter == nullptr)
        return;
    if (js::NativeSpec const* const spec = getter->spec()) {
        to.put_lazy_accessor(key, spec, nullptr, *interpreter.current_realm(), js::Enumerable | js::Configurable);
        return;
    }
    if (js::NativeFunction::Callback const* const steps = getter->closure())
        define_attribute(interpreter, to, name, *steps);
}

}

bool in_dedicated_worker(Realm::Internals const& in) { return in.worker != nullptr && !in.worker->shared(); }

void install_worker_scope(Realm::Internals& in, std::vector<js::PropertyKey> const& language_globals)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    js::Object* const global = interpreter.global();

    // What a window's navigator and a URL answer with, kept before the
    // window is taken out.
    js::Object* const navigator_proto = in.prototype("Navigator");
    js::Object* const url_proto = in.prototype("URL");

    for (js::PropertyKey const& key : global->own_keys()) {
        if (!key.is_atom() || std::find(language_globals.begin(), language_globals.end(), key) != language_globals.end())
            continue;
        std::string const name = key.as_atom()->to_utf8();
        if (std::find(std::begin(shared_names), std::end(shared_names), name) == std::end(shared_names))
            global->remove_own(key);
    }

    // The scope's prototype chain (WebIDL §3.7.4): the scope,
    // DedicatedWorkerGlobalScope.prototype or SharedWorkerGlobalScope's,
    // WorkerGlobalScope.prototype, EventTarget.prototype. A [Global]
    // interface's members are the global object's own.
    bool const shared = in.worker != nullptr && in.worker->shared();
    js::Object* const scope_proto = define_interface(in, "WorkerGlobalScope", in.prototype("EventTarget"));
    js::Object* const own_proto = define_interface(in, shared ? "SharedWorkerGlobalScope" : "DedicatedWorkerGlobalScope", scope_proto);
    global->set_prototype(own_proto);

    define_getter(in, *global, "self", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return js::Value::object(interp.global_this());
    });
    // [Replaceable]: an assignment puts a data property in its place.
    define_getter(
        in, *global, "name",
        [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            return internals.string(internals.worker_name);
        },
        [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            interp.global()->put(interp.key("name"), js::argument(args, 0), js::default_attributes);
            return js::Value::undefined();
        });

    // WorkerLocation (HTML §10.3.3): the script's URL, part by part.
    js::Object* const location_proto = define_interface(in, "WorkerLocation", nullptr);
    if (url_proto != nullptr) {
        for (std::string_view const part : { "href", "origin", "protocol", "host", "hostname", "port", "pathname", "search", "hash" })
            share_getter(interpreter, *url_proto, *location_proto, part);
    }
    define_operation(interpreter, *location_proto, "toString", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const location = this_value.is_object() ? dynamic_cast<UrlObject*>(this_value.as_object()) : nullptr;
        if (location == nullptr)
            return interp.throw_type_error("Illegal invocation");
        return internals_of(interp).string(location->url.serialize());
    });
    in.window_values["location"] = js::Value::object(interpreter.heap().allocate<UrlObject>(location_proto, in.url));
    define_getter(in, *global, "location", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return internals_of(interp).window_values["location"];
    });

    // WorkerNavigator (HTML §10.3.2).
    js::Object* const worker_navigator_proto = define_interface(in, "WorkerNavigator", nullptr);
    if (navigator_proto != nullptr) {
        for (std::string_view const member : { "userAgent", "appCodeName", "appName", "appVersion", "platform", "product", "language",
                 "languages", "onLine", "hardwareConcurrency", "globalPrivacyControl", "locks", "storage" })
            share_getter(interpreter, *navigator_proto, *worker_navigator_proto, member);
    }
    in.window_values["navigator"] = js::Value::object(interpreter.heap().allocate<PlainPlatformObject>(worker_navigator_proto, in.realm_record));
    define_getter(in, *global, "navigator", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return internals_of(interp).window_values["navigator"];
    });

    // A shared worker speaks only through the ports of its connections, and
    // hears of each new one by its `connect` event.
    if (shared) {
        define_operation(interpreter, *global, "close", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            if (internals.worker != nullptr)
                internals.worker->close();
            return js::Value::undefined();
        });
    }

    // postMessage(message, transfer) and (message, options): to the Worker
    // in the document that started this worker.
    if (!shared)
    define_operation(interpreter, *global, "postMessage", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        js::Interpreter::Roots const roots(interp);
        std::optional<std::vector<js::Value>> const transfer = transfer_or_options(internals, js::argument(args, 1));
        if (!transfer)
            return std::nullopt;
        std::shared_ptr<SerializedMessage const> const message
            = structured_serialize_for_another_agent(internals, js::argument(args, 0), *transfer);
        if (!message)
            return std::nullopt;
        if (internals.worker != nullptr)
            internals.worker->post(message);
        return js::Value::undefined();
    });
    if (!shared) {
        define_operation(interpreter, *global, "close", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            if (internals.worker != nullptr)
                internals.worker->close();
            return js::Value::undefined();
        });
    }

    // importScripts(...urls) (HTML §10.3.1): every URL parsed before any is
    // fetched; then each fetched, judged and run in turn, here and now. One
    // that cannot be had is a NetworkError; what a script throws is thrown
    // on to the caller.
    define_operation(interpreter, *global, "importScripts", 0, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        // A module worker imports; importScripts is a TypeError there (HTML §10.3.1).
        if (internals.worker != nullptr && internals.worker->module())
            return interp.throw_type_error("Failed to execute 'importScripts' on 'WorkerGlobalScope': Module scripts don't support importScripts().");
        std::vector<net::Url> urls;
        for (js::Value const& argument : args) {
            std::optional<std::string> const text = internals.to_utf8(argument);
            if (!text)
                return std::nullopt;
            std::optional<net::Url> url = net::parse_url(*text, &internals.base_url());
            if (!url)
                return internals.throw_dom_exception("SyntaxError",
                    "Failed to execute 'importScripts' on 'WorkerGlobalScope': The URL '" + *text + "' is invalid.");
            urls.push_back(std::move(*url));
        }
        for (net::Url const& url : urls) {
            std::string const address = url.serialize();
            auto const network_error = [&internals, &address](std::string const& why) {
                internals.console("error", "importScripts: '" + address + "' " + why);
                return internals.throw_dom_exception("NetworkError",
                    "Failed to execute 'importScripts' on 'WorkerGlobalScope': The script at '" + address + "' failed to load.");
            };
            std::string source;
            if (url.scheme == "data") {
                std::optional<net::DataUrlPayload> const payload = net::parse_data_url(url);
                if (!payload)
                    return network_error("is not a data: URL");
                source.assign(payload->bytes.begin(), payload->bytes.end());
            } else if (url.scheme == "blob") {
                auto const entry = blob_for(internals, url.serialize(true));
                if (!entry)
                    return network_error("names nothing");
                source.assign(entry->bytes.begin(), entry->bytes.end());
            } else {
                if (!internals.hooks.fetch_resource)
                    return network_error("could not be fetched: this host fetches nothing");
                net::ResourceRequest request;
                request.destination = "script";
                net::FetchResult const result = internals.hooks.fetch_resource(url, request, internals.request_guard(net::ResourceKind::Script));
                if (!result.response)
                    return network_error("failed to load: " + result.error);
                if (result.response->status < 200 || result.response->status > 299)
                    return network_error("failed to load: HTTP " + std::to_string(result.response->status));
                std::string const* const type = net::find_header(result.response->headers, "Content-Type");
                std::string const essence = type ? mime_essence(*type) : std::string();
                if (!is_javascript_type(essence))
                    return network_error("was not run: its MIME type ('" + essence + "') is not a JavaScript one");
                source.assign(result.response->body.begin(), result.response->body.end());
            }
            ++internals.stats.external_fetched;
            js::Outcome const outcome = interp.run_script(source, address);
            if (!outcome.ok) {
                if (interp.terminated())
                    return std::nullopt;
                return interp.throw_value(outcome.value);
            }
        }
        return js::Value::undefined();
    });

    static constexpr std::string_view scope_events[] = { "message", "messageerror", "error", "rejectionhandled",
        "unhandledrejection", "languagechange", "offline", "online" };
    static constexpr std::string_view shared_scope_events[] = { "connect", "error", "rejectionhandled",
        "unhandledrejection", "languagechange", "offline", "online" };
    if (shared)
        define_event_handlers(in, *global, shared_scope_events);
    else
        define_event_handlers(in, *global, scope_events);

    // AnimationFrameProvider (HTML §8.11): a dedicated worker's frames.
    if (shared)
        return;
    define_operation(interpreter, *global, "requestAnimationFrame", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        js::Value const callback = js::argument(args, 0);
        if (!js::Interpreter::is_callable(callback))
            return interp.throw_type_error("Failed to execute 'requestAnimationFrame' on 'DedicatedWorkerGlobalScope': parameter 1 is not of type 'Function'.");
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
}

}
