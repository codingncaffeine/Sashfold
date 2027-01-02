#pragma once

// What a page loads, asked of the window's side: every document, stylesheet,
// script, picture, request of a script's and WebSocket. The connections, the
// cookies, the cache, the lists and the reader's extensions are the window's;
// a page has a Loader of its own that asks with messages of bytes
// (core/Wire.h), so that it may be in a process that reaches no network.
//
// The page numbers what it asks for, and is told of each by its number: what
// came, and before that whatever the page has its say in (its policy on an
// address or a response), a body as it arrives, or that its file is being
// saved. Whose container and tab it is, the window's side knows and no
// message says.
//
// The order of Ask and Tell is the wire's: a new one goes at its end.

#include "net/Csp.h"
#include "net/FetchPool.h"
#include "net/Http.h"
#include "net/PostedForm.h"
#include "net/RequestOwner.h"
#include "net/Stopper.h"
#include "net/WebSocket.h"
#include "ui/Browser.h"
#include "ui/HistoryWire.h"

#include <atomic>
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
#include <thread>
#include <variant>
#include <vector>

namespace sashfold::ui::loading {

// An address on its own.
struct Place {
    net::Url is;
    template<typename Wire> void fields(Wire& wire)
    {
        wire::Address address { is };
        wire(address);
    }
};

// Which of the loader's ways it is asked for by.
enum class Way : std::uint8_t {
    Document,
    DocumentAhead,
    Post,
    PostAhead,
    PostInFrame,
    Subresource,
    Frame,
    Prefetch,
    Background,
    Resource,
    ResourceInBackground,
    Handed, // the document kept under `handed`, which a page of another site asked for
};
// What becomes of a document that is a file to save.
enum class Files : std::uint8_t { Given, Refused, Saved };

// A script's request (net::ResourceRequest).
struct Request {
    net::ResourceRequest is;
    template<typename Wire> void fields(Wire& wire)
    {
        bool asks_first = is.preflight != nullptr;
        plain(wire, is);
        wire(asks_first);
        if (!asks_first)
            return;
        net::ResourceRequest first;
        if constexpr (!Wire::reads)
            first = *is.preflight;
        plain(wire, first);
        if constexpr (Wire::reads)
            is.preflight = std::make_shared<net::ResourceRequest const>(std::move(first));
    }

private:
    template<typename Wire> static void plain(Wire& wire, net::ResourceRequest& of)
    {
        wire(of.method, of.headers, of.body, of.credentials, of.follow_redirects, of.destination, of.no_cors, of.beacon, of.synchronous, of.outlives_page);
    }
};

// The page's guard, but for what it decides: that it is asked.
struct Guard {
    bool judges_addresses = false;
    bool judges_responses = false;
    bool upgrade_insecure = false;
    bool client_opaque = false;
    std::optional<Place> client;
    std::optional<std::string> referrer;
    template<typename Wire> void fields(Wire& wire) { wire(judges_addresses, judges_responses, upgrade_insecure, client_opaque, client, referrer); }
};

// Which document asks (net::RequestOwner). `of_tab`: it is a tab's page.
struct Owner {
    bool of_tab = false;
    std::int64_t frame = 0;
    std::int64_t parent_frame = -1;
    std::uint64_t flow = 0;
    std::string document;
    std::string parent_document;
    std::string sent_by;
    bool sent_by_opaque = false;
    template<typename Wire> void fields(Wire& wire) { wire(of_tab, frame, parent_frame, flow, document, parent_document, sent_by, sent_by_opaque); }
};

struct Resource {
    net::ResourceKind is = net::ResourceKind::Other;
    template<typename Wire> void fields(Wire& wire)
    {
        auto bit = static_cast<std::uint16_t>(is);
        wire(bit);
        if constexpr (Wire::reads) {
            if (bit == 0 || (bit & (bit - 1)) != 0 || bit > static_cast<std::uint16_t>(net::ResourceKind::Ping))
                wire.refuse();
            else
                is = static_cast<net::ResourceKind>(bit);
        }
    }
};

// What one Stop ends: the requests of one document. Of none, and of one that
// is gone already.
inline constexpr std::uint64_t never_stopped = 0;
inline constexpr std::uint64_t stopped_already = ~std::uint64_t { 0 };

// --- What a page asks ---

struct Begin {
    std::uint64_t number = 0;
    Way way = Way::Document;
    Place url;
    Place first_party;
    std::string referrer;
    Resource kind;
    bool bypass_cache = false;
    std::optional<net::PostedForm> form;
    std::optional<Request> request;
    Guard guard;
    Owner owner;
    std::uint64_t stops_with = never_stopped;
    bool as_it_arrives = false; // the body is told in pieces too
    bool given_ahead = false; // a prefetch whose result the page looks at
    Files files = Files::Given;
    std::uint64_t handed = 0;
    // A frame's document, asked for by a page that can show the frame as
    // another page's (FrameMayGo): one of another site is then kept, as a
    // tab's is.
    bool frame_may_go = false;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(number);
        wire.word(way, Way::Handed);
        wire(url, first_party, referrer, kind, bypass_cache, form, request, guard, owner, stops_with, as_it_arrives, given_ahead);
        wire.word(files, Files::Saved);
        wire(handed, frame_may_go);
    }
};
struct Stop {
    std::uint64_t with = 0;
    template<typename Wire> void fields(Wire& wire) { wire(with); }
};
// Why not, to a question of the window's side; nothing: it may.
struct Judged {
    std::uint64_t question = 0;
    std::optional<std::string> refusal;
    template<typename Wire> void fields(Wire& wire) { wire(question, refusal); }
};
struct Preconnect {
    Place url;
    Place first_party;
    bool name_only = false;
    template<typename Wire> void fields(Wire& wire) { wire(url, first_party, name_only); }
};
struct OpenSocket {
    std::uint64_t number = 0;
    Place url;
    std::vector<std::string> protocols;
    std::string origin;
    Place first_party;
    Guard guard;
    Owner owner;
    template<typename Wire> void fields(Wire& wire) { wire(number, url, protocols, origin, first_party, guard, owner); }
};
struct SendOnSocket {
    std::uint64_t number = 0;
    bool binary = false;
    std::vector<std::uint8_t> data;
    template<typename Wire> void fields(Wire& wire) { wire(number, binary, data); }
};
struct CloseSocket {
    std::uint64_t number = 0;
    std::optional<std::int32_t> code;
    std::string reason;
    template<typename Wire> void fields(Wire& wire) { wire(number, code, reason); }
};
struct AbortSocket {
    std::uint64_t number = 0;
    template<typename Wire> void fields(Wire& wire) { wire(number); }
};
// So many bytes of what it sent have been taken by the page.
struct TookFromSocket {
    std::uint64_t number = 0;
    std::uint64_t bytes = 0;
    template<typename Wire> void fields(Wire& wire) { wire(number, bytes); }
};

using Ask = std::variant<Begin, Stop, Judged, Preconnect, OpenSocket, SendOnSocket, CloseSocket, AbortSocket, TookFromSocket>;

// --- What it is told ---

// A result as the page has it: without the request's own headers and the
// cookies the server set, which are nothing a page is shown.
struct Result {
    net::FetchResult is;
    template<typename Wire> void fields(Wire& wire)
    {
        bool came = is.response.has_value();
        wire(came);
        if (came) {
            if constexpr (Wire::reads)
                is.response.emplace();
            net::FetchResponse& of = *is.response;
            wire::Address final_url { of.final_url };
            wire(of.status, of.status_text, of.headers, of.body, of.body_taken, final_url, of.from_cache, of.redirected, of.left_origin, of.origin_withheld,
                of.address);
        }
        std::optional<Place> failed_at;
        if (is.failed_at)
            failed_at = Place { *is.failed_at };
        wire(is.error, is.timing, failed_at, is.late_by, is.handed);
        if constexpr (Wire::reads) {
            if (failed_at)
                is.failed_at = std::move(failed_at->is);
        }
    }
};
struct Ended {
    std::uint64_t number = 0;
    Result result;
    template<typename Wire> void fields(Wire& wire) { wire(number, result); }
};
// A prefetch's result, for the page to look at: load_subresource is what
// answers with it.
struct Arrived {
    std::uint64_t number = 0;
    Result result;
    template<typename Wire> void fields(Wire& wire) { wire(number, result); }
};
// It waits for the reader and not for the network, or no longer does.
struct Waits {
    std::uint64_t number = 0;
    bool waits = false;
    template<typename Wire> void fields(Wire& wire) { wire(number, waits); }
};
// Questions, answered with Judged: of an address, of a response, and of what
// the server said to a preflight.
struct MayGo {
    std::uint64_t question = 0;
    std::uint64_t number = 0;
    Place url;
    bool redirected = false;
    template<typename Wire> void fields(Wire& wire) { wire(question, number, url, redirected); }
};
struct MayUse {
    std::uint64_t question = 0;
    std::uint64_t number = 0;
    Place url;
    std::vector<net::Header> headers;
    template<typename Wire> void fields(Wire& wire) { wire(question, number, url, headers); }
};
struct MayFollow {
    std::uint64_t question = 0;
    std::uint64_t number = 0;
    Result result;
    template<typename Wire> void fields(Wire& wire) { wire(question, number, result); }
};
// A body on its way (net::BodyTap).
struct BodyStep {
    enum class What : std::uint8_t { Request, Begin, Piece, Silence, End };
    std::uint64_t number = 0;
    What what = What::Request;
    Place url;
    std::string encoding;
    std::vector<std::string> policies;
    std::vector<std::uint8_t> piece;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(number);
        wire.word(what, What::End);
        wire(url, encoding, policies, piece);
    }
};
// The document is a file, and is being saved as the download of this id.
struct Taken {
    std::uint64_t number = 0;
    std::uint64_t download = 0;
    std::string name;
    template<typename Wire> void fields(Wire& wire) { wire(number, download, name); }
};
struct SocketOpen {
    std::uint64_t number = 0;
    std::string protocol;
    template<typename Wire> void fields(Wire& wire) { wire(number, protocol); }
};
struct SocketMessage {
    std::uint64_t number = 0;
    bool binary = false;
    std::vector<std::uint8_t> data;
    template<typename Wire> void fields(Wire& wire) { wire(number, binary, data); }
};
struct SocketSent {
    std::uint64_t number = 0;
    std::uint64_t bytes = 0;
    template<typename Wire> void fields(Wire& wire) { wire(number, bytes); }
};
struct SocketFailed {
    std::uint64_t number = 0;
    std::string why;
    template<typename Wire> void fields(Wire& wire) { wire(number, why); }
};
struct SocketClosed {
    std::uint64_t number = 0;
    std::int32_t code = 0;
    std::string reason;
    bool clean = false;
    template<typename Wire> void fields(Wire& wire) { wire(number, code, reason, clean); }
};

using Tell = std::variant<Ended, Arrived, Waits, MayGo, MayUse, MayFollow, BodyStep, Taken, SocketOpen, SocketMessage, SocketSent, SocketFailed, SocketClosed>;

std::vector<std::uint8_t> encode(Ask const& ask);
std::vector<std::uint8_t> encode(Tell const& tell);
// Nothing for bytes that are no message, cut short, or run on past its end.
std::optional<Ask> decode_ask(std::uint8_t const* bytes, std::size_t size);
std::optional<Tell> decode_tell(std::uint8_t const* bytes, std::size_t size);

// --- Documents that are files ---

// The download a document turned out to be, set from any thread.
class TakenFile {
public:
    void set(std::uint64_t download, std::string name)
    {
        m_name = std::move(name);
        m_download.store(download);
    }
    std::uint64_t download() const { return m_download.load(); } // 0: none
    std::string const& name() const { return m_name; } // once there is one
private:
    std::string m_name;
    std::atomic<std::uint64_t> m_download { 0 };
};

// What a page hands its loader for a file to be saved: the sink itself is made
// on the window's side. It takes nothing here.
class SavedThere final : public net::BodySink {
public:
    explicit SavedThere(std::shared_ptr<TakenFile> file)
        : taken(std::move(file))
    {
    }
    bool accepts(int, std::vector<net::Header> const&) override { return false; }
    bool write(std::uint8_t const*, std::size_t) override { return false; }
    void end(bool) override { }
    std::shared_ptr<TakenFile> const taken;
};

// Takes what is a file to save, and none of it: its request ends there.
class RefusingSink final : public net::BodySink {
public:
    bool accepts(int status, std::vector<net::Header> const& headers) override;
    bool write(std::uint8_t const*, std::size_t) override { return false; }
    void end(bool) override { }
};

// --- The window's side ---

// Threads for what a page waits for: as many as are wanted at once, kept for
// the next. Shared by every page's desk.
class Errands {
public:
    ~Errands() { close(); }
    // False once closed: it is not done.
    bool submit(std::function<void()> work);
    // Waits for what runs. Not from an errand.
    void close();

private:
    void run();
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::deque<std::function<void()>> m_queue;
    std::vector<std::thread> m_threads;
    std::size_t m_idle = 0;
    bool m_closed = false;
};

// The site of a document at an address, for the page that shows it: of what is
// shown where the address is of the source or the article of a page. Empty for
// one that is of no site (data:, about:), which any page may show.
std::string site_shown(net::Url const& url);

// Which site a page is of. None until its first document has come, which may
// be from anywhere. From any thread.
class PageSite {
public:
    explicit PageSite(std::string is)
        : m_is(std::move(is))
    {
    }
    std::string is() const
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return m_is;
    }
    // Whether a document from there is for a page of another site.
    bool is_foreign(net::Url const& from);
    // The same of a frame's document, which gives the page no site: whether
    // it is of a site, and of another than the page's.
    bool frames_another_site(net::Url const& from) const;
    // A page that is another page's frame: the site of the tab it is in,
    // under which its own site keeps what it stores there.
    void set_within(std::string tab_site);
    std::string within() const;
    // Whether the page may speak for an address (an origin is one too): its
    // site's own, or one that is no site's. `what` is what it asked, which is
    // noted when it may not.
    bool may_speak_for(net::Url const& address, char const* what) const;
    bool may_speak_for(std::string_view address, char const* what) const;
    // And for a place that something is stored in: its site's own, or what
    // another site keeps inside its pages (bindings::storage_within).
    bool may_store_in(std::string_view place, char const* what) const;
    // Whether something there may be of an origin: its site's, no one's, or
    // that of a page it has in a frame (`frames` notes one).
    bool may_be_from(std::string_view origin) const;
    void frames(net::Url const& document);
    // Asked of the first site it is to be of: false when that one's pages are
    // in a process already, which is not this page's.
    void set_first(std::function<bool(std::string const& site)> may_be);
    // A file of the reader's is read by the pages of files. Any other page
    // passes on the one that the window last sent its tab to, and no more.
    void send_to(net::Url const& file);
    bool may_read(net::Url const& file, bool as_document) const;

private:
    mutable std::mutex m_mutex;
    std::string m_is;
    std::string m_sent_to;
    std::string m_within;
    std::set<std::string> m_framed;
    std::function<bool(std::string const&)> m_may_be;
};

// A document of another site than the page's that asked for it: kept here as
// it comes, and given to the page that will show it. From any thread.
class HandedDocument {
public:
    HandedDocument(net::Url asked, net::Url from, std::uint64_t group, std::shared_ptr<net::Stopper> stopper);
    std::uint64_t number() const { return m_number; }
    net::Url const& asked() const { return m_asked; }
    net::Url const& from() const { return m_from; }
    std::uint64_t group() const { return m_group; }

    // What there is to tell of it, in order; the last is an Ended.
    void tell(Tell one);
    // From now on told to a page, which has all that came so far first, and
    // ended with that page's requests.
    void give(std::function<void(Tell)> to, std::shared_ptr<net::Stopper> const& ends_with);
    void stop(); // no page is to have it

private:
    std::uint64_t const m_number;
    net::Url const m_asked;
    net::Url const m_from;
    std::uint64_t const m_group; // of the requests of the page that asked
    std::shared_ptr<net::Stopper> const m_stopper;
    std::unique_ptr<net::Stopper::Cut> m_cut;
    std::mutex m_mutex;
    std::vector<Tell> m_told;
    std::function<void(Tell)> m_to;
};

// The ones a page was led to last, until the window has taken one to the page
// that will show it, and there until that one asks. (Two: a site that did not
// answer over HTTPS, and the same over plain HTTP.) From any thread.
class HandedOver {
public:
    // `most`: how many it keeps, the oldest going first. A page is led to
    // one document at a time; its frames ask for many at once.
    explicit HandedOver(std::size_t most = 2)
        : m_most(most)
    {
    }
    void keep(std::shared_ptr<HandedDocument> one);
    std::shared_ptr<HandedDocument> take(std::uint64_t number);
    void drop(std::uint64_t group); // if it is one of these requests
    void close();

private:
    std::mutex m_mutex;
    bool m_closed = false;
    std::size_t const m_most;
    std::deque<std::shared_ptr<HandedDocument>> m_last;
};

// Where one page's asks are heard and carried out. Safe from any thread.
// The documents a page could not be given, and why: what the window goes by
// when the page says that the reader is to be warned. From any thread.
class Failures {
public:
    void note(net::Url const& url, std::string error);
    // The last there was of that host.
    std::optional<std::string> of(std::string const& host) const;

private:
    static constexpr std::size_t most = 16;
    mutable std::mutex m_mutex;
    std::deque<std::pair<std::string, std::string>> m_last;
};

class Desk : public std::enable_shared_from_this<Desk> {
public:
    struct Of {
        std::string container;
        std::int64_t tab = -1; // the number extensions know it by
        // What saves a document that is a file, told which download it is;
        // null where there is no folder to save to.
        std::function<std::shared_ptr<net::BodySink>(std::string const& referrer, std::function<void(std::uint64_t download, std::string name)> taken)> save;
        std::shared_ptr<Failures> failures = nullptr; // null: nobody asks
        // Whether the reader has opened a file of theirs there: no other page
        // is given one, whatever it says it is. Null: it is not asked.
        std::shared_ptr<std::atomic<bool> const> reads_files = nullptr;
        // The page's site, where each has pages of its own; and the document
        // on its way from this page to another's, or to this one.
        std::shared_ptr<PageSite> site = nullptr;
        std::shared_ptr<HandedOver> handed = nullptr;
        // Where frames of other sites are pages of their own: the documents
        // of this page's frames that are, until the window has made a page
        // for each. Null: a frame's document is the page's, whoever's it is.
        std::shared_ptr<HandedOver> frames_handed = nullptr;
        // A page that is a frame of a tab's page: the address of that page,
        // which its requests are made for, whatever it says.
        std::shared_ptr<net::Url const> framed_under = nullptr;
    };
    Desk(Loader& loader, std::shared_ptr<Errands> errands, Of of, std::function<void(std::vector<std::uint8_t>)> tell);

    void hear(std::vector<std::uint8_t> const& bytes);
    // The page is gone: its requests end, but for the ones that outlive it.
    void close();

private:
    struct Question {
        bool answered = false;
        std::optional<std::string> refusal;
    };
    struct Socket {
        std::shared_ptr<net::WebSocket> is; // null until it has been let go
        std::shared_ptr<net::Backlog> backlog = std::make_shared<net::Backlog>();
        std::optional<CloseSocket> close; // asked for before there was one
    };
    // The most of a page's requests that have a thread waiting for them.
    static constexpr std::size_t most_at_once = 64;

    void begin(Begin ask);
    void carry_out(Begin const& ask);
    void open(OpenSocket const& ask);
    // What is done on a thread of its own, and what is said when the session
    // has ended before it could be.
    struct Errand {
        std::function<void()> work;
        std::function<void()> too_late;
    };
    void errand(Errand one);
    void errand_over();
    // The load of a document that may turn out to be another site's.
    struct Document;
    std::shared_ptr<Document> document_of(Begin const& ask, std::shared_ptr<net::Stopper> stopper);
    void came(Document& of, BodyStep step);
    void hand_over(Document& of, net::Url const& from, std::string error);
    void document_ended(Begin const& ask, std::shared_ptr<Document> const& of, net::FetchResult result);
    void note_failure(Begin const& ask, net::FetchResult const& result);
    void say(Tell const& tell) { m_tell(encode(tell)); }
    void ended(std::uint64_t number, net::FetchResult result);
    std::optional<std::string> judged(std::function<Tell(std::uint64_t question)> const& ask);
    net::RequestGuard guard_of(Guard const& guard, std::uint64_t number);
    net::RequestOwner owner_of(Owner const& owner, std::uint64_t stops_with);
    net::ResourceRequest request_of(Begin const& ask);
    std::shared_ptr<net::BodySink> sink_of(Begin const& ask, std::shared_ptr<Document> const& of = nullptr);
    std::shared_ptr<Socket> socket_of(std::uint64_t number);

    Loader& m_loader;
    std::shared_ptr<Errands> const m_errands;
    Of const m_of;
    std::function<void(std::vector<std::uint8_t>)> const m_tell;

    std::mutex m_mutex;
    std::condition_variable m_judged;
    bool m_closed = false;
    std::uint64_t m_last_question = 0;
    std::map<std::uint64_t, Question> m_questions;
    std::map<std::uint64_t, std::shared_ptr<net::Stopper>> m_stoppers;
    std::set<std::uint64_t> m_stopped; // whose asks may still be on their way
    std::map<std::uint64_t, std::shared_ptr<Socket>> m_sockets;
    std::size_t m_at_once = 0;
    std::deque<Errand> m_waiting;
};

// --- The page's side ---

// While one of these lives on a thread, the documents that thread asks for on
// behalf of frames may be kept by the window when they are another site's
// (Begin::frame_may_go): whoever asks can show such a frame as a page of its
// own. Without one a frame's document always comes to the page.
class FrameMayGo {
public:
    FrameMayGo();
    ~FrameMayGo();
    FrameMayGo(FrameMayGo const&) = delete;
    FrameMayGo& operator=(FrameMayGo const&) = delete;
    static bool now();

private:
    bool m_before;
};

// A loader like any other to the page and its workers, who hold on to it.
class AskingLoader final : public Loader, public std::enable_shared_from_this<AskingLoader> {
public:
    // `send` gives the window's side a message. `beside` is the window's own
    // loader, where the browser's own pages look after what it keeps (its
    // cookies, its cache); null in a page that has no such business. `wake`
    // is called when something the page may be looking out for has come.
    AskingLoader(std::function<void(std::vector<std::uint8_t>)> send, Loader* beside, std::function<void()> wake, std::function<void()> gone);
    ~AskingLoader() override;

    // What the window's side says, on any thread.
    void hear(std::vector<std::uint8_t> const& bytes);

    net::FetchResult load(net::Url const& url, std::string const& referrer, bool bypass_cache, std::string_view container) override;
    net::FetchResult load_subresource(net::Url const& url, net::Url const& first_party, std::string const& referrer, net::ResourceKind kind,
        net::RequestGuard const& guard, std::string_view container) override;
    net::FetchResult load_frame(net::Url const& url, net::Url const& first_party, std::string const& referrer, net::RequestGuard const& guard,
        std::string_view container, std::shared_ptr<net::BodySink> sink) override;
    std::shared_ptr<net::FetchTicket> prefetch(net::Url const& url, net::Url const& first_party, std::string const& referrer, net::ResourceKind kind,
        std::string_view container, std::function<void(net::FetchResult const&)> arrived) override;
    bool fetch_in_background(net::Url const& url, net::Url const& first_party, std::string const& referrer, net::ResourceKind kind,
        std::string_view container, std::function<void(net::FetchResult const&)> done) override;
    bool load_resource_in_background(net::Url const& url, net::Url const& first_party, std::string const& referrer, net::ResourceRequest const& request,
        net::RequestGuard const& guard, std::string_view container, std::function<void(net::FetchResult const&)> done) override;
    void preconnect(net::Url const& url, net::Url const& first_party, bool name_only, std::string_view container) override;
    net::FetchResult submit(net::Url const& url, std::string const& referrer, PostedForm const& form, std::string_view container) override;
    net::FetchResult submit_in_frame(net::Url const& url, net::Url const& first_party, std::string const& referrer, PostedForm const& form,
        net::ResourceKind kind, net::RequestGuard const& guard, std::string_view container) override;
    std::shared_ptr<net::FetchTicket> submit_ahead(net::Url const& url, std::string const& referrer, PostedForm const& form,
        std::string_view container) override;
    bool ahead_pending(net::Url const& url, net::ResourceKind kind, std::string_view container) override;
    std::shared_ptr<net::FetchTicket> load_ahead(net::Url const& url, std::string const& referrer, bool bypass_cache, std::string_view container,
        std::shared_ptr<net::BodyTap> tap) override;
    std::shared_ptr<net::FetchTicket> load_ahead_into(net::Url const& url, std::string const& referrer, bool bypass_cache, std::string_view container,
        std::shared_ptr<net::BodyTap> tap, std::shared_ptr<net::BodySink> sink) override;
    std::shared_ptr<net::FetchTicket> load_handed(std::uint64_t number, std::shared_ptr<net::BodyTap> tap) override;
    net::FetchResult load_resource(net::Url const& url, net::Url const& first_party, std::string const& referrer, net::ResourceRequest const& request,
        net::RequestGuard const& guard, std::string_view container) override;
    std::shared_ptr<net::WebSocket> open_websocket(net::WebSocket::Request request, net::WebSocket::Events events, net::Url const& first_party,
        net::RequestGuard const& guard, std::string& refused, std::string_view container) override;

    Cleared clear_data(std::int64_t since, bool cookies, bool cache) override;
    std::size_t blocked_requests() const override;
    std::size_t blocked_requests_for(std::string_view host) const override;
    bool requires_https(std::string_view host) const override;
    std::vector<SiteCookie> site_cookies(std::string_view host, std::string_view container) override;
    std::size_t remove_site_cookies(std::string_view host, std::string_view container, std::string_view name, std::string_view domain,
        std::string_view path) override;
    std::vector<std::string> cookie_containers() const override;

private:
    class Socket;
    struct Pending {
        std::shared_ptr<net::FetchTicket> ticket = std::make_shared<net::FetchTicket>();
        net::RequestGuard guard = {};
        std::function<std::optional<std::string>(net::FetchResult const&)> preflight_refusal = {};
        std::function<void(net::FetchResult const&)> arrived = {};
        std::function<void(net::FetchResult const&)> done = {};
        std::shared_ptr<net::BodyTap> tap = {};
        std::shared_ptr<TakenFile> taken = {};
        std::shared_ptr<AskingLoader> kept = {}; // for a request that outlives the page
        // With m_mutex held: `arrived` is at work on what came, and the end
        // that was heard meanwhile, which waits for it.
        bool arriving = false;
        std::optional<Ended> ended = {};
    };
    struct Group {
        std::uint64_t number = 0;
        std::unique_ptr<net::Stopper::Cut> cut;
    };

    std::shared_ptr<net::FetchTicket> ask(Begin ask, Pending pending);
    net::FetchResult answer(Begin ask, Pending pending) { return this->ask(std::move(ask), std::move(pending))->take(); }
    void send(Ask const& ask) { m_send(encode(ask)); }
    std::shared_ptr<Pending> pending(std::uint64_t number);
    void end(Ended told);
    // The group the calling thread's requests end with, and the number a new
    // one is to have (it is followed once its first request is on its way).
    std::uint64_t group_of(std::shared_ptr<net::Stopper> const& stopper, bool& made);
    void follow(std::uint64_t number, std::shared_ptr<net::Stopper> const& stopper);
    std::shared_ptr<Socket> socket_of(std::uint64_t number, bool over = false);
    static std::string ahead_key(net::Url const& url, net::ResourceKind kind);

    std::function<void(std::vector<std::uint8_t>)> const m_send;
    Loader* const m_beside;
    std::function<void()> const m_wake;
    std::function<void()> const m_gone;

    std::mutex m_mutex;
    std::uint64_t m_last = 0;
    std::map<std::uint64_t, std::shared_ptr<Pending>> m_pending;
    std::map<net::Stopper*, Group> m_groups;
    std::vector<Group> m_more_groups;
    std::map<std::string, std::shared_ptr<net::FetchTicket>> m_ahead;
    std::map<std::uint64_t, std::shared_ptr<Socket>> m_sockets;
    // A PDF's pages are drawn where the PDF is open: here.
    net::FetchPool m_drawing { 2 };
    // What arrived ahead is looked at (a picture is decoded) side by side,
    // and not by the thread that hears the window: all else the page is
    // told would wait for it.
    net::FetchPool m_arriving { 4 };
};

// A page's loader and the desk it asks, in one process.
std::shared_ptr<Loader> asking_loader(Loader& loader, std::shared_ptr<Errands> errands, Desk::Of of, std::function<void()> wake);

}
