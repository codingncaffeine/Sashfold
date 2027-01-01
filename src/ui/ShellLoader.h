#pragma once

// The shell's Loader: navigations go through the fetch choke point with the
// session's cookie jar and cache, and the file: scheme serves local pages —
// a shell concern, so the engine's fetch stays network-only. The session's
// blocklists are asked before any request leaves: a refused request costs
// no connection at all.

#include "ext/Store.h"
#include "net/Cache.h"
#include "net/Connections.h"
#include "net/Cookies.h"
#include "net/Csp.h"
#include "net/FetchPool.h"
#include "net/Filters.h"
#include "net/Hsts.h"
#include "ui/Browser.h"

#include <atomic>
#include <condition_variable>
#include <ctime>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::ui {

// What a script's own request brings with it: that the script waits for
// it, and what has to be asked of the server once the extensions have let
// the request go — why it may not, or nothing.
struct ScriptAsks {
    bool synchronous = false;
    bool outlives_page = false;
    std::function<std::optional<std::string>(net::Url const&)> first;
};

class ShellLoader final : public Loader {
public:
    net::FetchResult load(net::Url const& url, std::string const& referrer,
        bool bypass_cache, std::string_view container = {}) override;
    net::FetchResult load_subresource(net::Url const& url, net::Url const& first_party,
        std::string const& referrer, net::ResourceKind kind = net::ResourceKind::Other,
        net::RequestGuard const& guard = {}, std::string_view container = {}) override;
    net::FetchResult load_resource(net::Url const& url, net::Url const& first_party,
        std::string const& referrer, net::ResourceRequest const& request,
        net::RequestGuard const& guard = {}, std::string_view container = {}) override;
    std::shared_ptr<net::FetchTicket> prefetch(net::Url const& url, net::Url const& first_party,
        std::string const& referrer, net::ResourceKind kind, std::string_view container = {},
        std::function<void(net::FetchResult const&)> arrived = {}) override;
    bool fetch_in_background(net::Url const& url, net::Url const& first_party, std::string const& referrer,
        net::ResourceKind kind, std::string_view container, std::function<void(net::FetchResult const&)> done) override;
    bool load_resource_in_background(net::Url const& url, net::Url const& first_party, std::string const& referrer,
        net::ResourceRequest const& request, net::RequestGuard const& guard, std::string_view container,
        std::function<void(net::FetchResult const&)> done) override;
    std::shared_ptr<net::FetchTicket> load_ahead(net::Url const& url, std::string const& referrer,
        bool bypass_cache, std::string_view container = {}, std::shared_ptr<net::BodyTap> tap = nullptr) override;
    net::FetchResult load_frame(net::Url const& url, net::Url const& first_party, std::string const& referrer,
        net::RequestGuard const& guard, std::string_view container, std::shared_ptr<net::BodySink> sink) override;
    std::shared_ptr<net::FetchTicket> load_ahead_into(net::Url const& url, std::string const& referrer, bool bypass_cache,
        std::string_view container, std::shared_ptr<net::BodyTap> tap, std::shared_ptr<net::BodySink> sink) override;
    net::FetchResult download(net::Url const& url, std::string const& referrer, std::vector<net::Header> const& headers,
        std::shared_ptr<net::BodySink> const& sink, std::string_view container = {}) override;
    bool ahead_pending(net::Url const& url, net::ResourceKind kind, std::string_view container = {}) override;
    bool requires_https(std::string_view host) const override
    {
        return m_transport_security.known(host, static_cast<std::int64_t>(std::time(nullptr)));
    }
    void preconnect(net::Url const& url, net::Url const& first_party, bool name_only, std::string_view container = {}) override;
    net::FetchResult submit(net::Url const& url, std::string const& referrer, PostedForm const& form,
        std::string_view container = {}) override;
    net::FetchResult submit_in_frame(net::Url const& url, net::Url const& first_party, std::string const& referrer,
        PostedForm const& form, net::ResourceKind kind, net::RequestGuard const& guard, std::string_view container = {}) override;
    std::shared_ptr<net::FetchTicket> submit_ahead(net::Url const& url, std::string const& referrer,
        PostedForm const& form, std::string_view container = {}) override;
    std::shared_ptr<net::WebSocket> open_websocket(net::WebSocket::Request request, net::WebSocket::Events events,
        net::Url const& first_party, net::RequestGuard const& guard, std::string& refused, std::string_view container = {}) override;
    std::string cookies_for(net::Url const& url, std::string_view container = {}, net::Url const* first_party = nullptr) override;
    void set_cookie(net::Url const& url, std::string_view set_cookie_line, std::string_view container = {}, net::Url const* first_party = nullptr) override;
    std::size_t blocked_requests() const override { return m_blocked.load(); }
    std::size_t blocked_requests_for(std::string_view host) const override;
    std::vector<SiteCookie> site_cookies(std::string_view host, std::string_view container = {}) override;
    std::size_t remove_site_cookies(std::string_view host, std::string_view container = {}, std::string_view name = {},
        std::string_view domain = {}, std::string_view path = {}) override;
    std::vector<std::string> cookie_containers() const override;
    void end_private_session() override;
    void set_sign_in_ask(SignInAsk ask) override;
    Cleared clear_data(std::int64_t since, bool cookies, bool cache) override;
    net::Blocklists const* content_lists() const override { return m_filtering.load() ? &m_blocklists : nullptr; }

    // The lists every request is judged by. A navigation a list refuses
    // fails with an error beginning "blocked by " or, for a site to keep
    // away from, "kept off by ", then the list's name, a colon, the rule.
    void set_blocklists(net::Blocklists lists) { m_blocklists = std::move(lists); }
    // The reader's switch for blocking ads and trackers: off, the filter
    // lists judge nothing and hide nothing. The sites to keep away from are
    // kept away from either way. Safe from any thread.
    void set_filtering(bool on) { m_filtering.store(on); }
    // The reader's extensions, whose own addresses (chrome-extension:,
    // moz-extension:) this answers from their packages (ext/Resources.h).
    // Their cookies API reads and writes the jars kept here.
    void set_extensions(std::shared_ptr<ext::Store> extensions);
    bool filtering() const { return m_filtering.load(); }
    net::Blocklists const& blocklists() const { return m_blocklists; }

    net::HttpCache& cache() { return m_cache; }
    net::ConnectionPool& pool() { return m_pool; }
    // Called, on a thread of the loader's, each time a fetch asked for ahead
    // has its answer: a host whose loop sleeps wakes it. Set it before the
    // first load.
    void set_on_fetch_done(std::function<void()> wake) { m_fetches.set_on_done(std::move(wake)); }

    // What the session's fetches cost, by what they were for: the account
    // --render's report and --bench write and tools/perf-census.sh ranks.
    // A request the lists or the page's policy refused makes no entry, and
    // neither does a file: load; a fetch answered by the session cache is
    // counted, with no exchange behind it.
    struct Census {
        struct Kind {
            int fetches = 0; // through the choke point
            int cached = 0; // of them, answered by the cache with no request
            int failed = 0; // of them, without a response
            net::FetchTiming timing; // summed: the exchanges, the bytes, the milliseconds
            // The milliseconds a load on the shell's own thread stood
            // waiting for a fetch asked for ahead to arrive: the parser at a
            // script whose bytes were still on their way, a sheet's likewise.
            // The exchange's own time is in `timing`; this is the wait.
            double waited_ms = 0;
            void add(Kind const& other);
        };
        Kind document; // navigations
        Kind subdocument; // frames, objects and embeds
        Kind stylesheet;
        Kind script;
        Kind image;
        Kind font;
        Kind xhr; // fetch() and XMLHttpRequest
        Kind other; // media and the rest
        Kind& of(net::ResourceKind kind);
        Kind const& of(net::ResourceKind kind) const;
        Kind total() const;
    };
    Census census() const
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return m_census;
    }
    // The cookie jar of a container — the default's for an empty name —
    // made on first use; and the names of the containers that have one.
    net::CookieJar& cookies(std::string_view container = {});
    // The extensions hear of what changes in a jar.
    void watch_cookies(net::CookieJar& jar, std::string_view container);
    // And what was signed in to sites with there (net/HttpAuth.h).
    net::SignIns& sign_ins(std::string_view container = {});
    std::vector<std::string> container_names() const;
    // A question of the browser's own, asked on a thread of the pool's and
    // answered through the ticket: a GET with no cookies and no referrer
    // whose redirect is not followed (the answer may be the redirect), held
    // to a few seconds and a small body. The lists are not asked: it is no
    // page's request.
    std::shared_ptr<net::FetchTicket> ask_plainly(net::Url const& url);
    // A release fetched, checked and kept for the next start
    // (ui/UpdatePackage.h), all of it on a thread of the pool's: its list of
    // checksums, the signature and the archive for this build, with no
    // cookies and no referrer; the check against the release key; and, when
    // it passes, the three kept in `folder`. The ticket's answer has a
    // response when the release now waits there, and why it does not
    // otherwise.
    std::shared_ptr<net::FetchTicket> fetch_release(std::string version, std::string running, std::string folder);
    // The hosts that asked to be reached over HTTPS only (net/Hsts.h): one
    // list for the profile, as the cache and the connections are one.
    net::TransportSecurity& transport_security() { return m_transport_security; }

    // A form posted: as a page's own navigation, or into a frame of the page
    // at `first_party`.
    net::FetchResult post_form(net::Url const& url, net::Url const* first_party, std::string const& referrer, PostedForm const& form,
        net::ResourceKind kind, net::RequestGuard const& guard, std::string_view container);
private:
    std::shared_ptr<ext::Store> m_extensions;
    net::FetchResult load_extension(net::Url const& url, net::Url const* requester) const;
    // The same, put to the extension's service worker first where it may
    // answer: for the extension's own pages, and the reader's navigations.
    net::FetchResult load_extension_by_worker(net::Url const& url, net::Url const* requester, net::ResourceKind kind, std::string_view method,
        std::vector<net::Header> const* headers, std::vector<std::uint8_t> const* body) const;
    // The same for a request made of the loader: the extension whose file
    // it is may be listening for it.
    net::FetchResult load_extension_told(net::Url const& url, net::Url const* requester, net::Url const* first_party,
        net::RequestGuard const& guard, net::ResourceKind kind, std::string_view method, std::string_view container,
        std::vector<net::Header> const* headers = nullptr, std::vector<std::uint8_t> const* body = nullptr);
    static net::FetchResult checked_response(net::FetchResult result, net::RequestGuard const& guard);
    // load(), with the body told to `tap` as it arrives when one is given,
    // and offered to `sink`, with a download's own headers, when one is.
    net::FetchResult load_document(net::Url const& url, std::string const& referrer, bool bypass_cache,
        std::string_view container, std::shared_ptr<net::BodyTap> const& tap, std::shared_ptr<net::BodySink> const& sink = nullptr,
        std::vector<net::Header> const* download_headers = nullptr);
    // The refusal for a request — the lists', then the page's guard's —
    // or nullopt when it may go. Asked of the URL requested and of every
    // redirect hop alike.
    std::optional<std::string> refusal(net::Url const& url, net::Url const* first_party, net::ResourceKind kind,
        net::RequestGuard const& guard, bool redirected);
    // The hop callback for a fetch: upgrades the hop when the guard asks,
    // then judges it.
    std::function<std::optional<std::string>(net::Url&)> hop_refusal(net::Url const* first_party, net::ResourceKind kind,
        net::RequestGuard const& guard);
    // One fetch's dealings with the reader's extensions (ext/Requests.h),
    // from the address it was asked for to the one it ends at; null when
    // no extension has a say.
    struct ExtensionWatch;
    std::shared_ptr<ExtensionWatch> extension_watch(net::Url const* first_party, net::RequestGuard const& guard, net::ResourceKind kind,
        std::string_view method, std::string_view container, std::vector<net::Header> const* headers = nullptr,
        std::vector<std::uint8_t> const* body = nullptr);
    // What the extensions say of the address the fetch goes to next: the
    // refusal, or nullopt with `url` the address they leave it — another,
    // when one of them sent it elsewhere.
    std::optional<std::string> extension_say(ExtensionWatch& watch, net::Url& url);
    // net::fetch, with the extensions asked first and at every redirect,
    // shown the headers that go and the ones that come, and told how it
    // ended. Every fetch a page's request ends in goes through here, once.
    net::FetchResult judged_fetch(net::Url const& url, net::FetchOptions& options, net::Url const* first_party, net::RequestGuard const& guard,
        net::ResourceKind kind, std::string_view container, ScriptAsks const& script = {});
    // How a request signs in: with what the container remembers, then as the
    // extensions that hear of it say, then as the reader does — who is asked
    // for a page, a frame and what a page has of its own origin, and not for
    // what it has from elsewhere.
    std::shared_ptr<net::SignInWays const> sign_in_ways(net::Url const* first_party, net::RequestGuard const& guard, net::ResourceKind kind,
        std::string_view container, std::shared_ptr<ExtensionWatch> watch, bool reader = true);
    // The reader's answer. Those who want the same for the same tab at once
    // ask once between them; what the reader declined is not asked for again
    // until the tab goes somewhere. `known` is looked at while waiting: what
    // was signed in with meanwhile, somewhere else.
    std::optional<net::Credentials> ask_reader_to_sign_in(SignInAsked asked, std::string const& key,
        std::function<std::optional<net::Credentials>()> const& known);
    void forget_declined(std::int64_t tab);
    // Enters a fetch's outcome and cost into the census, and hands it on.
    net::FetchResult noted(net::ResourceKind kind, net::FetchResult result);
    // The exchange itself, for a request already judged: what
    // load_subresource does when nothing was asked for ahead, and what a
    // prefetch does on a thread of the pool's.
    net::FetchResult fetch_subresource(net::Url const& url, net::Url const& first_party, std::string const& referrer,
        net::ResourceKind kind, net::RequestGuard const& guard, std::string const& container,
        std::shared_ptr<net::BodySink> const& sink = nullptr);
    // What was asked for ahead and not yet claimed, by kind, container and
    // address.
    struct Ahead {
        std::shared_ptr<net::FetchTicket> ticket;
        std::int64_t asked_at = 0; // unix seconds
        std::shared_ptr<net::Stopper> stop; // of the page it was asked for
    };
    static std::string ahead_key(net::Url const& url, net::ResourceKind kind, std::string_view container);

    // The loader's fetches run on several threads at once (net::FetchPool):
    // the cache, the pool and the jars each keep their own lock, and this one
    // keeps the census and the map the containers' jars are found in. The
    // lists are set before the first fetch and only read after it.
    mutable std::mutex m_mutex;
    Census m_census;
    net::CookieJar m_cookies; // the default container's
    std::map<std::string, net::CookieJar> m_container_jars; // by name; the cache and the pool are shared
    std::map<std::string, net::SignIns> m_sign_ins; // by container
    struct SignInWait {
        bool done = false;
        std::optional<net::Credentials> answer;
    };
    mutable std::mutex m_sign_in_mutex; // of what follows
    std::condition_variable m_signed_in;
    SignInAsk m_sign_in_ask;
    std::map<std::pair<std::int64_t, std::string>, std::shared_ptr<SignInWait>> m_signing_in;
    std::set<std::pair<std::int64_t, std::string>> m_declined;
    net::HttpCache m_cache;
    net::HttpCache m_private_cache; // the private tabs': in memory, emptied when the last of them closes
    net::HttpCache& cache_for(std::string_view container) { return container == private_container_name ? m_private_cache : m_cache; }
    net::ConnectionPool m_pool;
    net::TransportSecurity m_transport_security;
    net::Blocklists m_blocklists;
    std::atomic<bool> m_filtering { true };
    std::atomic<std::size_t> m_blocked { 0 };
    std::map<std::string, std::size_t, std::less<>> m_blocked_by_site; // by the host of the page that asked; under m_mutex
    std::map<std::string, Ahead> m_ahead; // under m_mutex
    std::map<std::string, std::int64_t> m_warmed; // origins a hint warmed, by when; under m_mutex
    // A hint's connection opens here, never on a thread a fetch is waiting for.
    net::FetchPool m_warming { 2 };
    // Last, so that it goes first: its threads use everything above.
    net::FetchPool m_fetches { 8 };
};

}
