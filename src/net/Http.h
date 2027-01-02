#pragma once

// HTTP/1.1, ours: request serialization, response parsing (status line,
// headers, Content-Length / chunked / read-to-close framing), content
// decoding (gzip, deflate in both zlib and raw spellings), redirect
// following, and persistent connections through a session's ConnectionPool
// — all behind fetch(), the one choke point every load passes through.
// https runs over the platform Tls seam where a backend exists, and speaks
// HTTP/2 (net/Http2Session) wherever the server chooses it by ALPN.

#include "net/Url.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::net {

struct Header {
    std::string name; // stored as received; lookups are case-insensitive
    std::string value;
    template<typename Wire> void fields(Wire& wire) { wire(name, value); } // (core/Wire.h)
};

struct FetchResponse {
    int status = 0;
    std::string status_text;
    std::vector<Header> headers;
    std::vector<std::uint8_t> body; // after content decoding
    // The body went to the request's sink (BodySink) as it arrived and is
    // not here: a download written to its file.
    bool body_taken = false;
    Url final_url; // where the redirect chain landed
    bool from_cache = false; // served by the HttpCache, no network touched
    bool redirected = false; // at least one redirect was followed on the way
    // One of the addresses on the way was of another origin than the one asked
    // for, wherever it ended: whoever may read its own origin's answers alone
    // may not read this one (Fetch's response tainting).
    bool left_origin = false;
    // A redirect led from one origin that is not the asker's to another: the
    // asker's own is no longer said (Fetch, "serializing a request origin"),
    // and the server has to allow "null".
    bool origin_withheld = false;
    // The request's headers as they went out on the last hop — the caller's,
    // the referrer, the cookies — for the net trace to show what was sent.
    std::vector<Header> sent_headers;
    // The address it came from, as numbers: the server's, or the proxy's.
    // For a cached copy, where the copy was had from, when that is known.
    std::string address;
};

// The head of a response as it arrives, a redirect's too, for whoever may
// change it (FetchOptions::edit_response). The address and from_cache are
// as in FetchResponse.
struct ResponseHead {
    int status = 0;
    std::string status_text;
    std::vector<Header> headers;
    std::string address;
    bool from_cache = false;
    std::string version = "HTTP/1.1"; // as its first line names it
};

// A request a page's script makes (fetch, XMLHttpRequest), as the loader
// and the host hook carry it: the method, the headers the script set, the
// body, whether cookies may flow, and whether a redirect is followed or
// handed back as the response.
struct FetchResult;

struct ResourceRequest {
    std::string method = "GET";
    std::vector<Header> headers;
    std::vector<std::uint8_t> body;
    bool credentials = true;
    bool follow_redirects = true;
    // What the response is for — "script" for a module script; empty for
    // fetch() and XMLHttpRequest — so the content-blocking rules can judge.
    std::string destination;
    // Sent without asking to read the answer of another origin (Fetch's mode
    // "no-cors"), and by navigator.sendBeacon().
    bool no_cors = false;
    bool beacon = false;
    // The script waits for the answer and runs nothing meanwhile (a
    // synchronous XMLHttpRequest).
    bool synchronous = false;
    // Seen through though its page goes meanwhile (a beacon, and what a
    // script asked for with keepalive).
    bool outlives_page = false;
    // The question to ask the server first (Fetch's CORS-preflight fetch),
    // and what its answer is judged by: why the request may not go, or
    // nothing. Set only for a host that said it asks (HostHooks::preflights).
    std::shared_ptr<ResourceRequest const> preflight;
    std::function<std::optional<std::string>(FetchResult const&)> preflight_refusal;
};

class ConnectionPool;
struct SignInWays;
class Stopper;
class CookieJar;
class HttpCache;
class TransportSecurity;

// A response body as it arrives, for whoever wants to look at it before it
// is whole (a document's preload scan): the bytes as they came off the
// wire, not yet decoded, and the Content-Encoding they are in. Only a
// successful response is kept — a redirect's body is not the one asked
// for — and each new one starts it over. The fetching threads append; any
// thread reads.
class BodyTap {
public:
    // Told what the tap is, where the one that looks at the body is not this
    // one: nothing is kept here then. Called on the fetching thread.
    class Relay {
    public:
        virtual ~Relay() = default;
        virtual void request(Url const& url) = 0;
        virtual void begin(std::string encoding, std::vector<std::string> policies) = 0;
        virtual void append(std::uint8_t const* data, std::size_t size) = 0;
        virtual void silence() = 0;
        virtual void end() = 0;
    };
    BodyTap() = default;
    explicit BodyTap(std::shared_ptr<Relay> relay)
        : m_relay(std::move(relay))
    {
    }
    // The address a request goes to, before each hop: where the response
    // begun next is from.
    void request(Url const& url)
    {
        if (m_relay)
            return m_relay->request(url);
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_requested = url;
    }
    // A successful response: its body is kept from here, with what its
    // headers say of it.
    void begin(std::string encoding, std::vector<std::string> policies)
    {
        if (m_relay)
            return m_relay->begin(std::move(encoding), std::move(policies));
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_raw.clear();
        m_encoding = std::move(encoding);
        m_policies = std::move(policies);
        m_url = m_requested;
        m_open = !m_silent;
        ++m_response;
    }
    void append(std::uint8_t const* data, std::size_t size)
    {
        if (m_relay)
            return m_relay->append(data, size);
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_open)
            m_raw.insert(m_raw.end(), data, data + size);
    }
    // Nothing is to be looked at ahead of time: what comes off the wire is
    // not what the asker will be given.
    void silence()
    {
        if (m_relay)
            return m_relay->silence();
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_raw.clear();
        m_open = false;
        m_silent = true;
    }
    // Nothing more is appended to the response begun last.
    void end()
    {
        if (m_relay)
            return m_relay->end();
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_open = false;
    }
    std::size_t size() const
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return m_raw.size();
    }
    struct Snapshot {
        std::vector<std::uint8_t> raw;
        std::string encoding;
        Url url; // where it is from
        std::vector<std::string> policies; // its Content-Security-Policy headers
        std::uint64_t response = 0; // which response it is of, counting from 1
    };
    Snapshot snapshot() const
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return { m_raw, m_encoding, m_url, m_policies, m_response };
    }

private:
    std::shared_ptr<Relay> const m_relay;
    mutable std::mutex m_mutex;
    std::vector<std::uint8_t> m_raw;
    std::string m_encoding;
    Url m_requested;
    Url m_url;
    std::vector<std::string> m_policies;
    bool m_open = false;
    bool m_silent = false;
    std::uint64_t m_response = 0;
};

// Where a response's body goes when it is not to be kept in memory: the
// file a download is written to as it arrives, however large it is. When
// the headers of a response that is not a redirect being followed have
// come, the sink is asked whether it takes the body. If it does, every
// piece is handed to it as it comes off the wire and nothing of the body is
// kept in the response (FetchResponse::body_taken), which is then neither
// decoded nor stored in the cache — so a sink takes only a body that has no
// Content-Encoding, and says no to any other. All of it is called on the
// thread that reads the response.
class BodySink {
public:
    virtual ~BodySink() = default;
    // The address a request goes to, before each hop: where the response
    // asked about next is from.
    virtual void request(Url const& url) { (void)url; }
    virtual bool accepts(int status, std::vector<Header> const& headers) = 0;
    // The next piece of a body that was accepted. False ends the exchange
    // where it is: the reader stopped the download, or the disk is full.
    virtual bool write(std::uint8_t const* data, std::size_t size) = 0;
    // No more of that body comes. `whole`: it arrived to its end, by its
    // framing; false for a connection lost, a stream reset or a write()
    // that said no.
    virtual void end(bool whole) = 0;
};

// Makes "null" of the Origin a request carries where a redirect takes it from
// one origin that is not that one to yet another; whether it did.
bool withhold_origin(std::vector<Header>& headers, Url const& from, Url const& to);

struct FetchOptions {
    // Cuts the request short (net/Stopper.h): it then ends as `aborted`.
    std::shared_ptr<Stopper> stop;
    int max_redirects = 20;
    std::size_t max_body = 64u * 1024u * 1024u;
    // Cookies flow only when a jar is given. first_party is the top-level
    // document URL; when it names another host, the jar stays closed in both
    // directions (third-party cookies blocked by default). Null
    // first_party marks the request itself as the navigation.
    CookieJar* cookie_jar = nullptr;
    Url const* first_party = nullptr;
    // The hosts known to want HTTPS only (net/Hsts.h): every hop to one of
    // them goes out as https, before a connection is opened, and what a
    // response over HTTPS says of its host is remembered. Null keeps every
    // address as it was written.
    TransportSecurity* transport_security = nullptr;
    // Referer header value, already policy-shaped by the caller (the shell
    // applies strict-origin-when-cross-origin); empty sends none.
    std::string referrer;
    // The session cache: consulted before every connection
    // and fed by every cacheable 200. Null means no caching at all.
    HttpCache* cache = nullptr;
    // The session's persistent connections: a request goes out on a pooled
    // connection to its origin when one is idle, and the connection it used
    // is kept when the response leaves it reusable. Null means one
    // connection per request, closed after the response.
    ConnectionPool* pool = nullptr;
    // The request beyond a plain GET: the method, headers the caller adds
    // (each replacing the default of its name; Host, Content-Length,
    // Connection, Accept-Encoding and Cookie stay the exchange's own), and
    // a body sent with its length. A redirect keeps the method and body on
    // 307 and 308 and turns a POST into a GET on 301, 302 and 303, as
    // browsers do; with follow_redirects false a 3xx comes back as the
    // response itself. Only a GET consults or feeds the cache.
    std::string method = "GET";
    std::vector<Header> headers;
    std::vector<std::uint8_t> body;
    bool follow_redirects = true;
    // How long a single read of the response may wait for the server, in
    // milliseconds; zero waits for as long as the server takes, which is
    // what a page load does. A request that must not hang the caller (a
    // revocation list inside a handshake) sets a bound.
    int receive_timeout_ms = 0;
    // Asked before every redirect is followed, with the hop's URL — which
    // it may rewrite (an upgrade to https) — and answering the refusal
    // that ends the fetch, or nullopt to let the hop go. The caller's
    // blocklists and the page's Content Security Policy judge each hop
    // the way they judged the first request.
    std::function<std::optional<std::string>(Url& next)> hop_refusal;
    // Shown the fields of each request as it is about to be sent — every
    // one but Host, Content-Length and Connection, the cookies among them —
    // and may change them: add one, take one out, give one another value.
    // A refusal it answers ends the fetch before anything is sent. A cached
    // copy that answers is asked for in the same way, though nothing goes out.
    std::function<std::optional<std::string>(Url const& url, std::string const& method, std::vector<Header>& fields)> edit_request;
    // Shown the head of each response as it arrives, a redirect's too,
    // before anything is made of it (a cookie kept, a redirect followed),
    // and may change its status and headers: one it turns into a redirect
    // is followed as one. A refusal it answers ends the fetch. It is shown
    // a cached copy's head as well; the copy that is kept stays as the
    // server sent it.
    std::function<std::optional<std::string>(Url const& url, ResponseHead& head)> edit_response;
    // How the request signs in where the server asks for that (a 401;
    // net/HttpAuth.h): with what is remembered, what the address brings, or
    // what whoever is asked answers — and it is then made again. Not for a
    // request with an Authorization of the caller's own. Null: a 401 is a
    // response like any other.
    std::shared_ptr<SignInWays const> sign_in;
    // Told the body of the response as it arrives (BodyTap).
    std::shared_ptr<BodyTap> tap;
    // Offered the body of the response, to take in place of the response's
    // own keeping of it (BodySink). max_body does not bound a body it takes.
    std::shared_ptr<BodySink> sink;
    // Straight to the server, whatever the proxy settings say: how the
    // file those settings name (a proxy script) is itself fetched.
    bool direct = false;
    // The body is wanted as the server stores it, with no coding on top:
    // Accept-Encoding says identity. For a download picked up again by a
    // range of its bytes, which must be the file's own.
    bool identity = false;
    // HTTP/2 goes wherever TLS negotiates it. Over plain http:// it is
    // spoken only with prior knowledge (RFC 9113 Section 3.3), which no
    // browser uses on the open web: the loopback tests set this, since
    // ALPN needs TLS.
    bool http2_prior_knowledge = false;
    // The receive windows a new HTTP/2 connection grants, per stream and
    // for the connection (see Http2Config); zero keeps the defaults.
    std::uint32_t http2_stream_window = 0;
    // How long a new HTTP/2 connection lets a stream go silent when
    // receive_timeout_ms sets no bound (see Http2Config); zero keeps the
    // default.
    int http2_stall_ms = 0;
    std::uint32_t http2_connection_window = 0;
};

// What a fetch cost, in milliseconds, summed over its redirect hops: the
// name lookups, the TCP connects and the TLS handshakes of the connections
// it opened (none on a pooled connection), the wait for the first byte of
// each response after its request went out, and the rest of each body
// after that. `requests` counts the exchanges that went out on the wire —
// a fetch answered from the cache makes none — `reused` those of them on a
// pooled connection or an HTTP/2 session already up, and `http2` those
// carried over HTTP/2; `bytes` is what came in on the wire, before content
// decoding. total_ms is the whole call, the cache lookup and the content
// decoding included.
struct FetchTiming {
    double resolve_ms = 0;
    double connect_ms = 0;
    double tls_ms = 0;
    double first_byte_ms = 0;
    double body_ms = 0;
    double total_ms = 0;
    int requests = 0;
    int reused = 0;
    int http2 = 0;
    std::size_t bytes = 0;

    void add(FetchTiming const& other); // sums every field
    template<typename Wire> void fields(Wire& wire)
    {
        std::uint64_t size = bytes;
        wire(resolve_ms, connect_ms, tls_ms, first_byte_ms, body_ms, total_ms, requests, reused, http2, size);
        bytes = static_cast<std::size_t>(size);
    }
};

struct FetchResult {
    FetchResult() = default;
    // A result is written as its response and its error; the account is
    // the fetch's own to fill.
    FetchResult(std::optional<FetchResponse> the_response, std::string the_error)
        : response(std::move(the_response))
        , error(std::move(the_error))
    {
    }
    std::optional<FetchResponse> response;
    std::string error; // set when response is empty
    FetchTiming timing; // what the call cost, on failure too
    // Where it failed, when it was led to another address than the one
    // asked for and that is the one to name.
    std::optional<Url> failed_at;
    // Not zero: it is another site's document, which a page of this one is
    // not given. The browser's window keeps it under this number, for the
    // page that will show it (ui/LoaderDoor.h).
    std::uint64_t handed = 0;
    // How much longer it is before the answer comes, in ms on the asking
    // host's clock: only a host with a clock of its own says so.
    double late_by = 0;
};

// The choke point.
FetchResult fetch(Url const& url, FetchOptions const& options = {});

// What the process's revocation-list downloads have cost so far: each is
// made from inside a handshake, so its time is part of that handshake's.
struct RevocationStats {
    int fetches = 0;
    double ms = 0;
    std::size_t bytes = 0;
};
RevocationStats revocation_stats();

// Global Privacy Control (the GPC specification, §3): whether the reader
// asks every site not to sell or share their data — Sec-GPC: 1 on each
// request, navigator.globalPrivacyControl true. On unless the reader turns
// it off, as Brave and DuckDuckGo ship it. Safe from any thread.
void set_global_privacy_control(bool on);
bool global_privacy_control();

// A connection to the URL's origin opened ahead of any request to it (a
// page's <link rel=preconnect>, as every engine acts on) and left in the
// options' pool: the HTTP/2 session the first request will share, or an
// idle HTTP/1.1 connection. Nothing is opened when no pool is given, the
// pool has a session for the origin, or another fetch is opening one. A
// request that arrives while it connects waits for it, and connects on its
// own when it fails. True when a connection was opened here.
bool preconnect(Url const& url, FetchOptions const& options);

std::string const* find_header(std::vector<Header> const& headers, std::string_view name);
// Every value of a field the response may carry more than once.
std::vector<std::string> header_values(std::vector<Header> const& headers, std::string_view name);
// The same as one value, joined with commas (RFC 9110 §5.3); empty for none.
std::string joined_header(std::vector<Header> const& headers, std::string_view name);

// The UA policy token: compat-shaped, honest suffix.
std::string_view user_agent();
// The reader's languages, the one they would soonest read first, as
// language tags ("de-DE", "de", "en"): en-US then en until set. Every
// request states them (Accept-Language, each after the first a step less
// preferred) and navigator.languages answers with them. Safe from any
// thread; an empty list puts back en-US then en.
void set_languages(std::vector<std::string> languages);
std::vector<std::string> languages();
std::string accept_language();
// The tags in a list as a reader writes one — "de-DE, de, en", commas or
// spaces between — each kept when it is shaped as a language tag is, once,
// and at most ten of them.
std::vector<std::string> parse_language_list(std::string_view text);
// The languages a browser states for a locale as the system names it
// ("de_DE.UTF-8"): the locale, its language alone, then en-US and en.
// For none, or "C", en-US and en.
std::vector<std::string> languages_for_locale(std::string_view locale);

// Exposed for tests: parses one HTTP/1.1 response from a read callback
// (>0 bytes, 0 close, <0 error), applying framing but not content decoding.
// Interim 1xx responses are skipped; 204 and 304 carry no body.
struct RawResponse {
    int status = 0;
    std::string status_text;
    std::vector<Header> headers;
    std::vector<std::uint8_t> body;
    bool body_taken = false; // it went to the sink instead
    bool http10 = false; // the server speaks HTTP/1.0
    // The connection can carry another request: the body was delimited
    // (not read to close), nothing followed it, and neither the version nor
    // a Connection header asked for a close.
    bool keep_alive = false;
};
std::optional<RawResponse> read_response(
    std::function<std::ptrdiff_t(std::uint8_t*, std::size_t)> const& read,
    std::size_t max_body, bool head = false, BodyTap* tap = nullptr, // head: a HEAD's response carries no body
    BodySink* sink = nullptr);

// Exposed for tests: content decoding per Content-Encoding.
std::optional<std::vector<std::uint8_t>> decode_content(std::string_view encoding,
    std::vector<std::uint8_t> const& body, std::size_t max_output);

// What the first bytes of a body decode to while the rest is still to come
// (BodyTap): every byte decoded whole from them; nullopt for an encoding
// not known or bytes already malformed.
std::optional<std::vector<std::uint8_t>> decode_content_prefix(std::string_view encoding,
    std::vector<std::uint8_t> const& body, std::size_t max_output);

}
