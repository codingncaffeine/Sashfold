#pragma once

// The extensions' say on the requests pages make. Whoever carries a
// request out asks here before it leaves, and again for every redirect it
// is led through: the rules extensions gave (declarativeNetRequest,
// ext/NetRules.h) are matched on the thread that asks, with no script in
// the way, and the listeners extensions added (webRequest) are told — the
// ones that may answer are waited for.
//
// Only requests of the web are judged (http, https, ws, wss), and an
// extension has no say over what another's pages ask for. Of its own pages
// and its own files it is told as of any other request. A listener is never
// waited for by the thread it runs on.
//
// Every member may be called from any thread.

#include "ext/Bus.h"
#include "ext/MatchPattern.h"
#include "ext/NetRules.h"
#include "net/Http.h"
#include "net/HttpAuth.h"
#include "net/Url.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace sashfold::ext {

class Store;
struct ApiAnswer;
struct Loaded;

// A request, as whoever carries it out knows it.
struct RequestInfo {
    net::Url const* url = nullptr;
    // The document that asks, and the document of the tab it is in (the
    // same for a page's own requests); both null for a navigation the
    // reader began.
    net::Url const* initiator = nullptr;
    net::Url const* top = nullptr;
    RequestType type = RequestType::Other;
    std::string_view method = "GET";
    std::int64_t tab = -1; // the tab it is made for; -1 for none
    bool private_tab = false;
    // The number the request was given at an earlier address, for one that
    // a redirect led here; 0 for a new one.
    std::uint64_t request = 0;
    // The frame of the tab's page it is made in — for a frame's document,
    // the frame it is for — and the frame that one is in: 0 is the page's
    // own document, which is in none (-1).
    std::int64_t frame = 0;
    std::int64_t parent_frame = -1;
    // The sign-in the page that asks was opened for (watch_flow); 0: none.
    std::uint64_t flow = 0;
    // Whether the origin of the document that asks is no one's: a
    // sandboxed frame's, or a data: address's.
    bool opaque = false;
    // The names of the document that asks and of the one its frame is in
    // (net/RequestOwner.h).
    std::string document = {};
    std::string parent_document = {};
    // The question a browser asks another site before a script's request.
    bool preflight = false;
    // Whether the script that asks runs nothing until it is answered.
    bool synchronous = false;
    // What is sent with it, and of what type that is.
    std::vector<std::uint8_t> const* body = nullptr;
    std::string content_type = {};
};

// What stays with a request that was let go, for the steps it has still to
// take: its headers as they are sent, and the response's as they arrive.
struct RequestPass {
    std::uint64_t id = 0; // the number the webRequest events know it by
    std::vector<HeaderChange> request_headers; // the rules' changes, in the order they apply
    std::vector<HeaderChange> response_headers;
    // The request as the listeners are told of it.
    std::string url;
    std::string initiator; // the document that asks; empty for none
    std::string origin; // its origin
    std::string document; // the tab's document
    RequestType type = RequestType::Other;
    std::string method;
    std::int64_t tab = -1;
    std::int64_t frame = 0; // 0: the tab's own document
    std::int64_t parent_frame = -1;
    bool third_party = false;
    bool private_tab = false;
    bool heard = false; // there are webRequest listeners to tell of it
    bool opaque = false;
    bool preflight = false;
    mutable bool preflight_told = false; // some listener asked to see all of it: it is told of to the end
    bool synchronous = false;
    std::string document_id;
    std::string parent_document_id;
    std::string store; // the tab's cookie store, as Firefox's extensions name it
    std::string body; // what is sent, as the listeners are told of it (JSON); empty for nothing
    // The response, once its headers came.
    int status = 0;
    std::string status_line;
    std::string address;
    bool from_cache = false;
    std::vector<net::Header> headers;
    bool sent_on = false; // an extension answered the response's headers with another address
    bool refused = false; // an extension ended it
    // The server asked for signing in (401). The request may be made again,
    // which Firefox tells of from the start and Chrome not at all; and that
    // the response started is not said before it is known to be the answer.
    bool again = false;
    bool start_held = false;
    // Its headers as they were first shown and as they then went out.
    std::vector<net::Header> first_shown;
    std::vector<net::Header> first_sent;
};

struct RequestVerdict {
    enum class Kind : std::uint8_t { Go, Block, Redirect };
    Kind kind = Kind::Go;
    std::string by; // the name of the extension that refused it
    std::optional<net::Url> redirect; // where it is sent in place of where it was going
    // Null when nothing more is to be done for the request.
    std::shared_ptr<RequestPass> pass;
};

// The rules' changes applied to a request's or a response's headers. Of
// several changes to one header the first decides what the later may do:
// after a removal nothing, after a set or an append only an append.
void apply_header_changes(std::vector<net::Header>& headers, std::vector<HeaderChange> const& changes, bool response);

class Requests {
public:
    explicit Requests(Store& store);
    ~Requests();

    // Whether any extension has a say at all: false costs a request nothing.
    bool active();

    // Before the request leaves, and before each redirect is followed.
    RequestVerdict before_request(RequestInfo const& info);
    // The headers of a request about to be sent, which the rules and the
    // listeners may change. A refusal ends the request.
    std::optional<std::string> before_send(RequestPass& pass, net::Url const& url, std::vector<net::Header>& headers);
    // A response's status and headers as they arrive, which may be changed
    // too. A refusal ends the request.
    std::optional<std::string> headers_received(RequestPass& pass, net::Url const& url, net::ResponseHead& head);
    // A request for a file of an extension's own, answered with these
    // headers, or not (none): there is no exchange to tell of, only that it
    // was answered and is over.
    void served(RequestPass& pass, net::Url const& url, std::vector<net::Header> const* headers);
    // The request is over: it was answered, or failed with `error` (in the
    // words of whoever carried it out).
    void finished(RequestPass& pass, net::Url const& url, int status, bool from_cache, std::string_view error);
    // The filters extensions put on the request's response
    // (webRequest.filterResponseData, which only Firefox has): whether it
    // has any yet; and its body, whole and decoded, handed to each of them
    // a piece at a time, the one put on last first. What they write is the
    // body from then on. The thread waits until every filter is done.
    bool filtered(RequestPass const& pass);
    void filter_body(RequestPass const& pass, std::vector<std::uint8_t>& body);
    // A proxy on the way to `url` asked to be signed in to (the
    // webRequest.onAuthRequired event, with isProxy): the listeners are
    // told who asks and how, and the ones that may answer are waited for.
    // The first that gives a name and password decides; one that cancels
    // ends the asking with nothing. Nothing either when no one answers.
    struct SignIn {
        std::string username;
        std::string password;
    };
    // Any listener may call it off, which leaves the response as it is.
    struct SignInSay {
        std::optional<SignIn> given;
        bool called_off = false;
        std::optional<std::string> refusal; // ends the request
    };
    SignInSay auth_required(net::Url const& url, std::string_view scheme, std::string_view realm, std::string_view host,
        std::uint16_t port);
    // The same for the server itself, of a request that was told of before:
    // called off by one of Firefox's extensions, it ends.
    SignInSay auth_required(RequestPass& pass, net::Url const& url, net::HttpChallenge const& challenge, net::ResponseHead const& head);

    // A tab goes to a new page: what was counted for the page it had is
    // let go.
    void page_begins(std::int64_t tab);

    // A sign-in an extension began (identity.launchWebAuthFlow) ends when
    // the page it was opened in is sent to an address that is the
    // extension's alone and no site's: one that begins with one of `ends`.
    // The page's documents are watched for it here, where every request
    // and every redirect passes: the request for that address is refused —
    // there is nothing to fetch — and the address kept, for `flow_ended`
    // to hand over once.
    void watch_flow(std::uint64_t flow, std::vector<std::string> ends);
    std::optional<std::string> flow_ended(std::uint64_t flow);
    // How many sign-ins have reached their end and not been taken yet.
    std::size_t flows_ended() const { return m_flows_ended.load(); }
    void forget_flow(std::uint64_t flow);

    // The webRequest API's own calls: a listener added or taken away, and
    // a listener's answer to an event it was waited on for.
    ApiAnswer listeners_call(Context const& caller, std::string_view method, JsonValue const& args);
    // Where the extensions' backgrounds run on the thread that also makes
    // requests, a request that waits for a listener's answer has to let
    // the listener run: `pump` gives every background a turn, and answers
    // false when it cannot (the thread is inside one already). Only the
    // thread that sets it is ever asked to.
    void set_pump(std::function<bool()> pump);
    // Whether a request is waiting on a listener's answer now.
    bool waiting() const { return m_waiting.load() != 0; }
    // How long a request waits for the listeners that may answer for it
    // (five seconds unless said otherwise). A part of an extension that
    // let that pass is told of requests from then on without being waited
    // for, until it answers one again: a background that hangs does not
    // hold every request up in turn.
    void set_patience(std::chrono::milliseconds patience);

    // A request for one of an extension's own addresses, put to its service
    // worker first (the `fetch` event, Service Workers §4.6) where the worker
    // listens for them: what it answered with, or nothing where it left the
    // request to the package. A worker that does not answer in time is not
    // waited for again until it does.
    struct WorkerRequest {
        net::Url const* url = nullptr;
        std::string_view method = "GET";
        std::string_view destination; // as Request.destination names it
        std::vector<net::Header> const* headers = nullptr;
        std::vector<std::uint8_t> const* body = nullptr;
    };
    struct WorkerResponse {
        bool failed = false; // it answered with an error, or could not
        int status = 200;
        std::string status_text;
        std::vector<net::Header> headers;
        std::vector<std::uint8_t> body;
    };
    std::optional<WorkerResponse> ask_worker(WorkerRequest const& request);
    // The calls of the worker's side: that it listens, and its answers.
    ApiAnswer worker_call(Context const& caller, std::string_view method, JsonValue const& args);

    // The declarativeNetRequest API, called by one of an extension's parts.
    ApiAnswer rules_call(Context const& caller, std::string_view method, JsonValue const& args);

    // The number an extension asked to have shown on its button for a tab
    // (the requests its rules acted on there since the tab's page loaded);
    // nullopt when it did not ask.
    std::optional<std::uint64_t> badge_count(std::string_view extension, std::int64_t tab);
    // Counts every change to what badge_count answers.
    std::uint64_t badge_changes() const { return m_badge_changes.load(); }

    // The rules of an extension, for a test to look at: how many of each kind.
    struct Counts {
        std::size_t static_rules = 0; // in the rulesets that are on
        std::size_t dynamic_rules = 0;
        std::size_t session_rules = 0;
        std::vector<std::string> problems; // what was wrong with rules of its package, left out
    };
    Counts counts(std::string_view extension);

private:
    struct StaticRules {
        std::string id;
        std::string path;
        bool enabled = false;
        bool read = false; // its file was read (it is read when first turned on)
        RuleSet rules;
        std::set<std::uint32_t> disabled; // rules of it turned off one by one
    };
    struct Matched {
        std::uint32_t rule = 0;
        std::string ruleset;
        std::int64_t tab = -1;
        double at = 0; // milliseconds since 1970
    };
    struct Extension {
        std::string id;
        std::uint64_t revision = 0;
        std::shared_ptr<Loaded const> loaded;
        bool works_private = false;
        bool all_need_access = false; // declarativeNetRequestWithHostAccess alone: every action needs the site's leave
        bool feedback = false; // may ask which rules matched
        std::vector<StaticRules> statics;
        RuleSet dynamic;
        RuleSet session;
        std::size_t frame_rules = 0; // allowAllRequests rules, anywhere
        std::string file; // where its dynamic rules and switches are kept; empty: nowhere
        std::vector<std::string> problems;
        bool badge = false;
        std::map<std::int64_t, std::uint64_t> acted; // by tab
        std::deque<Matched> matched;
    };
    struct Decision {
        NetRule const* rule = nullptr; // the rule that decides; null for none
        std::string ruleset;
        std::optional<std::uint32_t> allow_priority; // the highest of the rules that let it through
        std::vector<std::pair<NetRule const*, std::string>> header_rules; // in the order they apply
    };

    // (All with the lock held.)
    void sync();
    void load(Extension& extension);
    void read_static(Extension& extension, StaticRules& ruleset);
    void count_frame_rules(Extension& extension);
    void write(Extension const& extension) const;
    Extension* find(std::string_view id);
    bool usable(Extension const& extension, NetRule const& rule, RequestInfo const& info) const;
    Decision decide(Extension& extension, NetRequest const& request, RequestInfo const& info);
    std::optional<net::Url> destination(Extension const& extension, NetRule const& rule, NetRequest const& request, net::Url const& url) const;
    void note(Extension& extension, NetRule const& rule, std::string const& ruleset, std::int64_t tab, bool counts);
    ApiAnswer update_rules(Extension& extension, RuleSet& rules, bool dynamic, JsonValue const& args);

    // --- webRequest ---------------------------------------------------------------
    struct Listener {
        std::uint64_t context = 0; // the part of the extension that listens, on the bus
        std::string extension;
        std::string event; // "onBeforeRequest"
        std::uint64_t number = 0; // the listener's own, in its context
        std::shared_ptr<Loaded const> loaded;
        std::vector<MatchPattern> urls; // empty: every address
        std::uint16_t types = 0; // RequestType bits; 0: every type
        std::optional<std::int64_t> tab;
        std::optional<std::int64_t> window;
        std::optional<bool> private_tabs; // only those, or none of them
        bool blocking = false; // its answer is waited for
        bool request_headers = false; // it is shown them
        bool response_headers = false;
        bool body = false; // and what is sent
        bool extra_headers = false; // the headers kept from Chrome's extensions, too
        std::thread::id thread; // where it runs
        std::size_t rank = 0; // of its extension: 0 for the one installed last

        bool chrome() const;
    };
    struct Answered {
        std::string id; // the extension's
        std::string extension; // its name
        bool chrome = true;
        bool extra_headers = false;
        std::size_t rank = 0;
        JsonValue response;
    };
    // What an event says beyond what every one does.
    struct More {
        std::string both; // of its details, for either browser's extensions
        std::string chrome;
        std::string firefox;
        std::vector<net::Header> const* request_headers = nullptr;
        std::vector<net::Header> const* response_headers = nullptr;
    };
    struct Wait {
        std::uint64_t context = 0;
        std::string extension;
        bool done = false;
        std::string response;
    };
    // A filter put on a request's response. The extension's side
    // (bindings/Extension.js) is sent
    //   {"type":"filter","filter":N,"what":"start"|"data"|"stop"|"error"[,"data":"<base64>"][,"error":"…"]}
    // and answers through webRequest.filter: "took" for each piece, once its
    // listeners have run, which the next one waits for; "write" with bytes;
    // and "close" or "disconnect", the last word. How many pieces it has
    // taken goes with that: the others are passed on as they came.
    struct Filter {
        std::uint64_t request = 0;
        std::uint64_t context = 0;
        std::thread::id thread;
        bool begun = false; // the response is being handed to it
        std::size_t taken = 0;
        std::vector<std::uint8_t> written;
        bool closed = false;
        bool disconnected = false;
    };
    ApiAnswer filter_call(Context const& caller, JsonValue const& args);
    void run_filter(std::uint64_t number, std::vector<std::uint8_t>& body);
    // The filters of a request that will have no body for them: led
    // elsewhere (`error`), or over without one.
    void end_filters(std::uint64_t request, std::string_view error);
    std::map<std::uint64_t, Filter> m_filters; // under the lock, as is the next
    std::map<std::uint64_t, std::set<std::string>> m_filterable; // requests under way: the extensions that may filter them
    std::atomic<std::size_t> m_filterable_count { 0 };
    // Tells the event's listeners of the request, each shown the headers
    // it asked for, and waits for the ones that may answer — unless their
    // answers are not wanted: the answers, in the order they are to be
    // heeded, the most lately installed extension's first.
    std::vector<Answered> tell(std::string_view event, RequestPass const& pass, net::Url const& url, More const& more, bool heeded = true);
    bool may_hear(Listener const& listener, RequestPass const& pass, net::Url const& url);
    std::size_t rank_of(std::string_view extension) const;
    // Where of several answers the request is sent, if one sends it
    // anywhere, and by whom.
    struct SentTo {
        net::Url url;
        std::string by;
    };
    static std::optional<SignIn> credentials_in(std::vector<Answered> const& answers, Answered const** by = nullptr);
    std::optional<SentTo> sent_to(std::vector<Answered> const& answers, RequestPass const& pass, net::Url const& url);
    // An extension is told that an answer of its was passed over.
    void passed_over(Answered const& answer, RequestPass const& pass, std::string_view action);
    void describe(RequestPass& pass, RequestInfo const& info, NetRequest const& request);
    struct Flow {
        std::vector<std::string> ends;
        std::optional<std::string> ended;
    };
    std::mutex m_flow_mutex;
    void count_flows();
    std::map<std::uint64_t, Flow> m_flows; // under m_flow_mutex
    std::atomic<std::size_t> m_flow_count { 0 };
    std::atomic<std::size_t> m_flows_ended { 0 };
    void refresh_listeners();
    std::vector<Listener> m_listeners; // under the lock
    std::uint64_t m_listeners_seen = 0; // the store's changes they were last brought in line with
    std::atomic<std::size_t> m_listener_count { 0 };
    struct Worker {
        std::uint64_t context = 0;
        std::thread::id thread; // where it runs
    };
    std::map<std::string, Worker, std::less<>> m_workers; // those that listen for requests, by extension; under the lock
    std::atomic<std::size_t> m_worker_count { 0 };
    std::map<std::uint64_t, Wait> m_waits; // by the reply's number; under the lock
    std::condition_variable m_answered;
    std::atomic<std::size_t> m_waiting { 0 };
    std::function<bool()> m_pump;
    std::thread::id m_pump_thread;
    std::chrono::milliseconds m_patience { 5000 };
    // One that signs in may have to ask the reader for what with.
    std::chrono::milliseconds m_sign_in_patience { 120000 };
    std::set<std::uint64_t> m_unanswering; // the contexts that let a wait run out; under the lock

    Store& m_store;
    std::mutex m_mutex;
    std::uint64_t m_seen = ~std::uint64_t { 0 }; // the store's changes when the extensions were last read
    std::vector<Extension> m_extensions; // the most lately installed first
    std::atomic<bool> m_any_rules { false };
    std::atomic<std::uint64_t> m_badge_changes { 0 };
    std::atomic<std::uint64_t> m_next_request { 1 };
};

}
