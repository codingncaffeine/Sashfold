#pragma once

// The browser shell, OS-free: tabs, history, the address bar,
// chrome painted through ThemeTokens, the page painted through a scrolled
// viewport, link hit-testing — everything a window needs except the window.
// The platform layer feeds it input and blits the frame it paints; the
// --script replay drives it headlessly the same way, so shell tests run on
// every OS in CI and chrome screenshots are byte-identical across them.
//
// Loads are synchronous and queued: a navigation is performed by tick(), so
// the caller can present the "loading" frame first. The event-loop
// integration of fetch arrives with the multi-process split.

#include "core/Bitmap.h"
#include "gpu/FramePlan.h"
#include "net/Csp.h"
#include "net/FetchPool.h"
#include "net/Filters.h"
#include "net/Http.h"
#include "net/HttpAuth.h"
#include "net/PostedForm.h"
#include "net/Proxy.h"
#include "net/Url.h"
#include "net/WebSocket.h"
#include "platform/Capture.h"
#include "platform/CaretBlink.h"
#include "platform/Input.h"
#include "platform/FileChooser.h"
#include "platform/Window.h"
#include "platform/Notifier.h"
#include "platform/OpenFile.h"
#include "ui/DownloadManager.h"
#include "ui/Settings.h"
#include "ui/Theme.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::platform {
class MessagePipe; // platform/linux/PageProcess.h
}

namespace sashfold::bindings {
class WorkerThreads;
}

namespace sashfold::auth {
class Transport; // auth/Transport.h
}

namespace sashfold::media {
class VideoPipeline; // media/VideoPipeline.h
}

namespace sashfold::dom {
class Element; // dom/Dom.h
}

namespace sashfold::ext {
class Store;
}

namespace sashfold::ui {

class SpellService;

// The container the private tabs are in: a name no reader can give a
// container of their own (it begins with a control character), so that
// nothing of it is ever written under a name, and whoever keeps things by
// container — the loader its cookies and cache, the shell what sites store —
// keeps this one's in memory alone.
inline constexpr std::string_view private_container_name = "\x01private";

// Where documents come from: the shell's loader goes through the fetch
// choke point with the session's cookie jar and cache; tests inject canned
// pages. This is also the seam a renderer-process boundary would cut at.
// What a form that posts sends along with its navigation.
using PostedForm = net::PostedForm;

// The Referer a request carries under strict-origin-when-cross-origin, the
// default policy: the whole address to the same origin, the origin alone
// across origins, nothing on an https-to-http downgrade, and nothing from
// a document that has no web address.
std::string default_referrer(net::Url const* from, net::Url const& to);

// Every request names the container its tab is in (empty for the
// default): a container has a cookie jar of its own, so a site in one
// never sees the cookies it set in another.
class Loader {
public:
    virtual ~Loader() = default;
    // `referrer` is already policy-shaped (empty = send none); bypass_cache
    // is a user reload.
    virtual net::FetchResult load(net::Url const& url, std::string const& referrer,
        bool bypass_cache, std::string_view container = {})
        = 0;
    // A resource a page asks for — a stylesheet, a picture, a script, a
    // font — fetched on the page's behalf: the same session, with
    // `first_party` (the page's URL) keeping third-party cookies out,
    // `kind` for the content-blocking rules to judge by, and the page's
    // own `guard` — its Content Security Policy's say on the URL and on
    // every redirect hop, honoured before any request leaves. A loader
    // that serves only documents says so.
    virtual net::FetchResult load_subresource(net::Url const& url, net::Url const& first_party,
        std::string const& referrer, net::ResourceKind kind = net::ResourceKind::Other,
        net::RequestGuard const& guard = {}, std::string_view container = {})
    {
        (void)url;
        (void)first_party;
        (void)referrer;
        (void)kind;
        (void)guard;
        (void)container;
        return { std::nullopt, "this loader serves documents only" };
    }
    // A frame's document, which may turn out to be a file to save: its body
    // is offered to the sink, and once that has taken it the call returns
    // with an error while the file goes on arriving, past the page's end too.
    // A loader that knows no sinks loads it as any other resource.
    virtual net::FetchResult load_frame(net::Url const& url, net::Url const& first_party, std::string const& referrer,
        net::RequestGuard const& guard, std::string_view container, std::shared_ptr<net::BodySink> sink)
    {
        (void)sink;
        return load_subresource(url, first_party, referrer, net::ResourceKind::Subdocument, guard, container);
    }
    // The same resource asked for AHEAD of the page's asking — named by its
    // markup, or chosen for one of its pictures — so that it is on its way,
    // or here, by the time load_subresource is called for it, which then
    // answers with what came. Nothing is waited for; a loader that fetches
    // nothing ahead does nothing, and the page's own asking still judges the
    // request by its guard.
    // The ticket says when it has come, for whoever holds a page back until
    // what its parse will wait for is here; null when nothing was asked for.
    // `arrived`, when given, is told the result on the thread that fetched
    // it as soon as it has come (a script parsed as it arrives) — not when
    // it was already on its way for another asker.
    virtual std::shared_ptr<net::FetchTicket> prefetch(net::Url const& url, net::Url const& first_party,
        std::string const& referrer, net::ResourceKind kind, std::string_view container = {},
        std::function<void(net::FetchResult const&)> arrived = {})
    {
        (void)arrived;
        (void)url;
        (void)first_party;
        (void)referrer;
        (void)kind;
        (void)container;
        return nullptr;
    }
    // A subresource the shell wants for itself — a notice's picture — asked
    // for on the loader's threads as the page would ask for it, and told to
    // `done` there when it has come or failed; nothing of it is kept for a
    // later asker. False, and `done` never called, for a loader with no
    // threads of its own.
    virtual bool fetch_in_background(net::Url const& url, net::Url const& first_party, std::string const& referrer,
        net::ResourceKind kind, std::string_view container, std::function<void(net::FetchResult const&)> done)
    {
        (void)url;
        (void)first_party;
        (void)referrer;
        (void)kind;
        (void)container;
        (void)done;
        return false;
    }
    // The same for a request of the page's with its own headers (a media
    // element's range of a file): load_resource on a thread of the loader's,
    // `done` told there. False, and `done` never called, for a loader with
    // no threads of its own.
    virtual bool load_resource_in_background(net::Url const& url, net::Url const& first_party, std::string const& referrer,
        net::ResourceRequest const& request, net::RequestGuard const& guard, std::string_view container,
        std::function<void(net::FetchResult const&)> done)
    {
        (void)url;
        (void)first_party;
        (void)referrer;
        (void)request;
        (void)guard;
        (void)container;
        (void)done;
        return false;
    }
    // A page's hint about an origin it will soon ask something of: a
    // connection opened to it now (preconnect), or with `name_only` its name
    // looked up (dns-prefetch). Done on threads of the loader's, never the
    // caller's; a loader that fetches nothing ahead does nothing.
    virtual void preconnect(net::Url const& url, net::Url const& first_party, bool name_only, std::string_view container = {})
    {
        (void)url;
        (void)first_party;
        (void)name_only;
        (void)container;
    }
    // A navigation that posts a form: load() with a method, a body and an
    // Origin — never from the cache or into it — and the same begun on
    // another thread. A redirect it meets is followed as browsers follow
    // one: 301, 302 and 303 with a GET and no body, 307 and 308 as it was.
    virtual net::FetchResult submit(net::Url const& url, std::string const& referrer, PostedForm const& form,
        std::string_view container = {})
    {
        (void)url;
        (void)referrer;
        (void)form;
        (void)container;
        return { std::nullopt, "this loader does not post" };
    }
    // The same into a frame of the page at `first_party`, under the guard of
    // the policy of the document the frame is in.
    virtual net::FetchResult submit_in_frame(net::Url const& url, net::Url const& first_party, std::string const& referrer,
        PostedForm const& form, net::ResourceKind kind, net::RequestGuard const& guard, std::string_view container = {})
    {
        (void)url;
        (void)first_party;
        (void)referrer;
        (void)form;
        (void)kind;
        (void)guard;
        (void)container;
        return { std::nullopt, "this loader does not post" };
    }
    virtual std::shared_ptr<net::FetchTicket> submit_ahead(net::Url const& url, std::string const& referrer,
        PostedForm const& form, std::string_view container = {})
    {
        (void)url;
        (void)referrer;
        (void)form;
        (void)container;
        return nullptr;
    }
    // Whether a resource asked for ahead is still on its way: asking for it
    // now would wait. False for one that has come, and for one nobody asked
    // for ahead.
    virtual bool ahead_pending(net::Url const& url, net::ResourceKind kind, std::string_view container = {})
    {
        (void)url;
        (void)kind;
        (void)container;
        return false;
    }
    // Whether the host asked to be reached over HTTPS only (HSTS): a
    // certificate warning for it offers no way on.
    virtual bool requires_https(std::string_view host) const
    {
        (void)host;
        return false;
    }
    // load(), begun on another thread: a ticket to ask after the document
    // by, so that the window is not held still while it comes. Null from a
    // loader that fetches where it is asked — and load() is then the way.
    // `tap`, when given, is told the document's body as it arrives.
    virtual std::shared_ptr<net::FetchTicket> load_ahead(net::Url const& url, std::string const& referrer,
        bool bypass_cache, std::string_view container = {}, std::shared_ptr<net::BodyTap> tap = nullptr)
    {
        (void)url;
        (void)referrer;
        (void)bypass_cache;
        (void)container;
        (void)tap;
        return nullptr;
    }
    // load_ahead(), with the document's body offered to a sink
    // (net::BodySink): a navigation that turns out to be a download is
    // written to its file as it arrives, and its ticket answers with a
    // response whose body was taken. A loader that knows no sinks loads as
    // it always did.
    virtual std::shared_ptr<net::FetchTicket> load_ahead_into(net::Url const& url, std::string const& referrer, bool bypass_cache,
        std::string_view container, std::shared_ptr<net::BodyTap> tap, std::shared_ptr<net::BodySink> sink)
    {
        (void)sink;
        return load_ahead(url, referrer, bypass_cache, container, std::move(tap));
    }
    // The document that another site's page was led to, which this page shows
    // (net::FetchResult::handed): nothing is asked for again. Null from a
    // loader that is given none.
    virtual std::shared_ptr<net::FetchTicket> load_handed(std::uint64_t number, std::shared_ptr<net::BodyTap> tap)
    {
        (void)number, (void)tap;
        return nullptr;
    }
    // A download's bytes, asked for where it is called: a navigation's
    // request with the caller's headers beside it (the range of a file gone
    // on with) and the body handed to the sink. A loader that knows no
    // sinks fetches the file whole and hands that over.
    virtual net::FetchResult download(net::Url const& url, std::string const& referrer, std::vector<net::Header> const& headers,
        std::shared_ptr<net::BodySink> const& sink, std::string_view container = {})
    {
        (void)headers;
        net::FetchResult result = load(url, referrer, true, container);
        if (!result.response || !sink)
            return result;
        sink->request(result.response->final_url);
        if (!sink->accepts(result.response->status, result.response->headers))
            return result;
        bool const written = sink->write(result.response->body.data(), result.response->body.size());
        sink->end(written);
        if (!written)
            return { std::nullopt, "the body was not taken to its end" };
        result.response->body.clear();
        result.response->body_taken = true;
        return result;
    }
    // A request a page's script makes — fetch(), XMLHttpRequest — carried
    // out on the page's behalf through the same session: the method, the
    // headers and the body as given, cookies only when the request allows
    // them, a redirect followed only when it asks, the page's guard
    // honoured as above.
    virtual net::FetchResult load_resource(net::Url const& url, net::Url const& first_party,
        std::string const& referrer, net::ResourceRequest const& request,
        net::RequestGuard const& guard = {}, std::string_view container = {})
    {
        (void)url;
        (void)first_party;
        (void)referrer;
        (void)request;
        (void)guard;
        (void)container;
        return { std::nullopt, "this loader serves documents only" };
    }
    // A WebSocket a page opens (HTML §9.3): judged by the content-blocking
    // lists as one of the page's requests and by its policy (`guard`), sent
    // with the cookies of its http(s) twin URL and the session's user agent,
    // the cookies its handshake sets kept. Null, with `refused` saying why,
    // when it may not go; a loader that fetches nothing refuses them all.
    virtual std::shared_ptr<net::WebSocket> open_websocket(net::WebSocket::Request request, net::WebSocket::Events events,
        net::Url const& first_party, net::RequestGuard const& guard, std::string& refused, std::string_view container = {})
    {
        (void)request;
        (void)events;
        (void)first_party;
        (void)guard;
        (void)container;
        refused = "this loader opens no WebSockets";
        return nullptr;
    }
    // document.cookie: the Cookie header the page would send, and a
    // Set-Cookie line a script wrote. A loader without a jar keeps none.
    virtual std::string cookies_for(net::Url const& url, std::string_view container = {}, net::Url const* first_party = nullptr)
    {
        (void)url;
        (void)container;
        (void)first_party;
        return {};
    }
    virtual void set_cookie(net::Url const& url, std::string_view set_cookie_line, std::string_view container = {}, net::Url const* first_party = nullptr)
    {
        (void)url;
        (void)set_cookie_line;
        (void)container;
        (void)first_party;
    }
    // What "clear browsing data" takes away of the session's: the cookies
    // first set and the cached responses stored at or after a moment, in
    // seconds since the epoch — all of them for 0 — in every container.
    // How many of each went. A loader that keeps neither clears nothing.
    struct Cleared {
        std::size_t cookies = 0;
        std::size_t cached = 0;
    };
    virtual Cleared clear_data(std::int64_t since, bool cookies, bool cache)
    {
        (void)since;
        (void)cookies;
        (void)cache;
        return {};
    }
    // How many requests the session's blocklists have refused so far.
    virtual std::size_t blocked_requests() const { return 0; }
    // And how many of them were asked for by pages of one site (a host).
    virtual std::size_t blocked_requests_for(std::string_view host) const
    {
        (void)host;
        return 0;
    }
    // The cookies a site's pages are sent, in one container: the ones set
    // for its host, and the ones a domain above it set for its subdomains.
    // With no host, every cookie of the container. Their values are not
    // given: how long each is, is.
    struct SiteCookie {
        std::string name;
        std::string domain;
        std::string path;
        std::size_t bytes = 0; // its name and value together
        bool host_only = true;
        bool secure = false;
        bool http_only = false;
        std::optional<std::int64_t> expires; // unix seconds; none for one that lasts the session
    };
    virtual std::vector<SiteCookie> site_cookies(std::string_view host, std::string_view container = {})
    {
        (void)host;
        (void)container;
        return {};
    }
    // Those cookies dropped — all of the site's, or with a name the one of
    // that name (and domain and path, when given); how many went.
    virtual std::size_t remove_site_cookies(std::string_view host, std::string_view container = {}, std::string_view name = {},
        std::string_view domain = {}, std::string_view path = {})
    {
        (void)host;
        (void)container;
        (void)name;
        (void)domain;
        (void)path;
        return 0;
    }
    // The containers there are cookies for, the default (empty) first.
    virtual std::vector<std::string> cookie_containers() const { return { std::string() }; }
    // The last private tab has closed: what was kept for the private
    // container (private_container_name) — its cookies, what it cached — is
    // let go of.
    virtual void end_private_session() { }
    // Who asks the reader to sign in, where a server or a proxy wants that
    // and nothing else answers. Called on the thread of the fetch, which
    // waits; it answers with nothing when the reader declines, when there is
    // nowhere to ask, or once `ended` says that nobody wants to know.
    struct SignInAsked {
        std::int64_t tab = -1; // whose page it is for
        std::string site; // the host and the port, as an address has them
        std::string realm; // what the server calls it, in its own words
        std::string username; // refused just now; empty when nothing was
        bool refused = false;
        bool in_the_clear = false; // what is typed can be read on its way
        bool proxy = false;
        std::function<bool()> ended;
    };
    using SignInAsk = std::function<std::optional<net::Credentials>(SignInAsked const&)>;
    virtual void set_sign_in_ask(SignInAsk ask) { (void)ask; }
    // The session's lists, for their element-hiding rules; null for a
    // loader without any.
    virtual net::Blocklists const* content_lists() const { return nullptr; }
};

struct PdfHandle; // ui/PdfViewer.h

struct HistoryEntry {
    net::Url url; // as navigated
    net::Url final_url; // where it landed: the base for relative links
    std::string title;
    std::vector<std::uint8_t> bytes; // the document itself: Back never refetches
    std::string content_type;
    // The document's Content-Security-Policy and -Report-Only header
    // values, kept with the bytes: a policy travels with its page through
    // Back and Forward.
    std::vector<std::string> csp_headers;
    std::vector<std::string> csp_report_only_headers;
    // Its Cross-Origin-Embedder-Policy and -Opener-Policy headers, likewise.
    std::vector<net::Header> cross_origin_headers;
    std::string refresh_header; // where it sends its reader on to, and when
    // The page that led here, or the extension that did: a page loaded
    // again is asked for as it was the first time. Empty: the reader.
    std::string sent_by;
    bool sent_by_opaque = false; // that page's origin was no one's
    std::string referrer; // what the page was asked for with, and says sent the reader there
    int status = 0;
    bool from_cache = false;
    bool internal = false; // an error page or about: page generated by the shell
    std::string error; // the loader's error, when internal
    // A certificate warning page that offers the way on: the random token
    // its "Proceed" link carries (about:certificate?proceed=<token>), and
    // the host and certificate (SHA-256, hex) the exception would be for.
    std::string certificate_token;
    std::string certificate_host;
    std::string certificate_sha256;
    // A warning that a site could not be reached over HTTPS, where the
    // reader's settings ask for it everywhere: the token its "Continue"
    // link carries (about:https-only?proceed=<token>), and the plain-HTTP
    // address the reader would go on to.
    std::string plain_http_token;
    std::string plain_http_url;
    int scroll_y = 0;
    // An entry a session restored: its title and scroll position are
    // known, its page is not — it is fetched again the first time the
    // entry is shown, and this replaces it.
    bool unloaded = false;
    // An entry the page's script pushed (history.pushState): the document it
    // was pushed from, under the address the script gave it. Going between
    // the two the document stays; come back to from another page, its own
    // address is fetched, as a restored entry's is.
    bool pushed = false;
    // The number its page has among those the window keeps of the tab, for
    // when it is gone back to from a page in another engine; 0: none.
    std::uint64_t page = 0;
    // In a page's own history: that this place is another site's, which the
    // page knows no more of than that it is there. It is the window's number
    // for it; 0: the page's own.
    std::uint64_t elsewhere = 0;
    // Its step in the tab's history (bindings::SessionHistory), which has the
    // script's states and the frames' places; -1: not in one yet.
    int step = -1;
    // When the navigation that fetched it began, on the shell's script
    // clock: the time origin of the realm its document is first shown in.
    // Spent by that showing: Back and Forward begin anew.
    double navigation_started = 0;
    // A PDF shown in the viewer: the document the viewer page asks about,
    // kept while the entry is (Back returns to it without a fetch).
    std::shared_ptr<PdfHandle> pdf;
    // The PDFs the page's frames, embeds and objects show, kept while the
    // entry is: their viewers ask for them for as long as the page lives.
    std::shared_ptr<std::vector<std::shared_ptr<PdfHandle>>> frame_pdfs
        = std::make_shared<std::vector<std::shared_ptr<PdfHandle>>>();
};

// One open menu as the chrome lays it out: its box, and a row for every
// item in order, a separator's thin row included.
struct MenuBox {
    Rect box;
    std::vector<Rect> rows;
    // A menu with more rows than it has room for: the strips at its top and
    // foot that scroll it, while the pointer rests on one or at a press.
    // Empty in a menu that shows all its rows.
    Rect scroll_up;
    Rect scroll_down;
};

struct ChromeLayout {
    Rect tab_strip;
    Rect toolbar;
    Rect content;
    // An extension's side panel, down the right of the content with its
    // strip on top: the content is that much narrower. Empty when none is open.
    Rect dock;
    Rect status;
    Rect back_button;
    Rect forward_button;
    Rect reload_button;
    Rect home_button; // after Reload while the reader's settings show one; empty otherwise
    // What the address bar says of the page's connection, at its left end:
    // the dot, and with it the words Not secure where they stand. A press
    // opens what is known of the site. Empty while the bar shows none.
    Rect site_button;
    Rect reader_button;
    Rect star_button; // bookmark the page in front, before the reader's button
    // The status bar along the window's foot while files are on their way
    // (the content ends above it), and the tube in it that fills. Empty else.
    Rect download_bar;
    Rect download_tube;
    Rect downloads_button; // before the star once something has been downloaded; empty until then
    // The buttons of the extensions that have one, before those, in the
    // order the extensions were installed: as many as the toolbar has room
    // for beside an address bar worth typing in.
    std::vector<Rect> extension_buttons;
    // The bookmarks bar under the toolbar — empty while it is not shown —
    // with the bookmarks of it that fit, left to right, by their ids, and
    // the chevrons at its right end when some did not.
    Rect bookmarks_bar;
    std::vector<Rect> bookmark_items;
    std::vector<std::uint64_t> bookmark_ids;
    Rect bookmarks_overflow;
    Rect menu_button; // the main menu, at the toolbar's right end
    Rect new_tab_button;
    Rect address;
    // The zoom of the page in front, inside the address bar's right end:
    // empty while that page is at the level every page begins at.
    Rect zoom_chip;
    // What the address bar offers for what is being typed, in a list hung
    // under it: its box and a row for each offer shown; empty while it is shut.
    Rect suggestions;
    std::vector<Rect> suggestion_rows;
    // The bar a page's question is asked in — may this site show
    // notifications — under the toolbar of the tab that asked: its
    // buttons, right to left, close (not now), Block, Allow. Empty unless
    // the tab in front has a question standing.
    Rect permission_bar;
    Rect permission_allow;
    Rect permission_block;
    Rect permission_close;
    Rect find_bar; // empty unless the find bar is open
    Rect find_box;
    Rect devtools; // empty unless the devtools panel is open
    Rect devtools_tree;
    Rect devtools_styles;
    Rect palette; // empty unless the command palette is open
    Rect palette_box; // its query box
    std::vector<Rect> palette_rows; // the commands shown, top to bottom
    std::vector<MenuBox> menus; // the open menu, then each submenu open from it; empty when none is
    std::vector<Rect> tabs;
    std::vector<Rect> tab_close_buttons;
    // The window's own controls at the tab strip's right end, drawn only
    // where the compositor leaves the frame to the client.
    bool window_controls = false;
    Rect minimize_button;
    Rect maximize_button;
    Rect close_button;
};

// A moment of local time, as the new-tab page shows it.
struct WallTime {
    int year = 1970;
    int month = 1; // 1 to 12
    int day = 1; // 1 to 31
    int weekday = 4; // 0 is Sunday
    int hour = 0;
    int minute = 0;
    int second = 0;
};

// What the shell has done for its pages since it started, for the
// instruments: counts and milliseconds, read by --bench and by a script's
// assertions and never reset — a script marks a moment and reads the
// difference. A restyle is the page's styles brought up to date, a relayout
// the page laid out whole, however either was asked for; a paint is the
// window's frame drawn again, its area in device pixels. The milliseconds
// include what a phase fetched: the sheets and the pictures come through
// the loader inside their phase.
struct Profile {
    std::uint64_t restyles = 0;
    // What the restyles computed: the elements, summed, and the restyles
    // that computed the whole document (the first, a new set of rules, a
    // change nothing bounds); the others computed only what had changed.
    std::uint64_t restyled_elements = 0;
    std::uint64_t whole_restyles = 0;
    std::uint64_t relayouts = 0;
    // Frames whose changes were paint's alone, taken by the boxes as laid
    // out without a layout (layout::restyle_in_place).
    std::uint64_t layouts_kept = 0;
    std::uint64_t paints = 0;
    // The frames for which the header alone was drawn again — a theme's
    // picture moved and nothing else had changed — and the page was not.
    std::uint64_t header_paints = 0;
    // The frames for which only a video's picture was painted again, where
    // the page last put it.
    std::uint64_t video_paints = 0;
    double video_paint_ms = 0;
    // The new frames the pages' animated pictures (GIF, PNG, WebP) gave
    // their pages to show: none for one out of view, in a tab not shown or
    // a window not seen, and one for a picture that skipped several.
    std::uint64_t picture_frames = 0;
    std::uint64_t painted_pixels = 0;
    // The times a page's stylesheets were collected — once as it is
    // parsed, and again whenever a script adds a sheet — and the times a
    // fetched sheet's bytes were decoded into text on the way: the same
    // bytes coming back from the cache are not decoded again.
    std::uint64_t sheet_collections = 0;
    std::uint64_t sheet_decodes = 0;
    // The fonts a page's text needed and the page was asked for: of the
    // ones its sheets declare, the ones fetched.
    std::uint64_t fonts_asked = 0;
    // A page committed: its markup parsed, the scripts that run as it is
    // parsed run, its stylesheets collected and its first styles resolved.
    double commit_ms = 0;
    double sheets_ms = 0; // stylesheets and fonts collected, and the sheets compiled
    // Two parts of that: the sheets' @font-face fonts asked for and
    // collected, and the sheets compiled into the style set.
    double fonts_ms = 0;
    double style_compile_ms = 0;
    double images_ms = 0; // pictures collected and decoded
    double restyle_ms = 0;
    double relayout_ms = 0; // the page's own layout
    double frames_ms = 0; // its frames' documents laid out and drawn
    double paint_ms = 0;
    // Of paint_ms, what an engine spent on the picture the window scrolls
    // itself: the page above and below its part of the window, and the
    // fixed boxes apart.
    double scroll_paint_ms = 0;
    // How many runs of bands off the view were painted.
    std::uint64_t scroll_strip_paints = 0;
    // Boxes an animation moves, shown apart from the page's bands: how
    // often the page was painted to ask whether one can be, how many
    // pictures of them were painted, and how many paintings of the page
    // had one apart.
    std::uint64_t plane_probes = 0;
    std::uint64_t plane_paints = 0;
    std::uint64_t paints_with_planes = 0;
    // How many new drawings of a canvas that is shown apart were handed to
    // the window with nothing of the page painted.
    std::uint64_t canvas_frames_apart = 0;
    // How many times the view's bands were painted, and how many times
    // they were shown as kept (the page had only moved).
    std::uint64_t view_band_paints = 0;
    std::uint64_t view_band_reuses = 0;
    double band_sign_ms = 0; // finding which bands changed
    double last_paint_ms = 0; // the most recent frame alone
};

struct PickerTold;
class DialogSheet; // ui/DialogSheet.h
class PageDialogs; // ui/PageDialogs.h

class Browser {
public:
    Browser(Loader& loader, Theme theme, int width, int height);
    ~Browser();
    Browser(Browser const&) = delete;
    Browser& operator=(Browser const&) = delete;

    void set_theme(Theme theme);
    Theme const& theme() const;
    // What stood in the way of the pictures the theme in use names — a file
    // that could not be read, or is no picture in a format read here — each
    // by the token that names it. Such a picture is left out and the rest of
    // the theme stands.
    std::vector<std::string> const& theme_problems() const;
    // Where downloads land. Empty disables downloading: a response the
    // engine cannot render then shows the unsupported-content page instead.
    void set_downloads_directory(std::string directory);
    // The ceiling on each page's script heap, in bytes (0: none). A page
    // whose scripts hold more has them stopped and its console says so; the
    // page stays as it is, and every other tab goes on. For the pages opened
    // from now on.
    void set_js_heap_limit(std::size_t bytes);
    // What the daily update check knows (ui/UpdateCheck.h): the release it
    // was told of when that is later than this build — else empty — and
    // whether the check is on. The main menu's first row and about:sashfold
    // say it; nothing is downloaded.
    // `waits`: that release has been fetched, checked against the release
    // key and kept for the next start, which puts it in place
    // (ui/UpdatePackage.h) — the row and the page then say that.
    // `installs`: this build is one that replaces itself with a newer
    // release, so the page says how and no longer that nothing is fetched.
    void set_update_notice(std::string newer_version, bool checks, bool waits = false, bool installs = false);
    // The desktop's notifier (platform/Notifier.h), which the caller keeps
    // for longer than the browser. With one, a page of a site the reader
    // has allowed shows its notifications through it, and a page that asks
    // has its question put to the reader in a bar under the toolbar.
    // Without one (as unsaid) every page is answered "denied".
    void set_notifier(platform::Notifier* notifier);
    // The cameras and microphones a page may use once the reader has let
    // its site. Without them (as unsaid) a page finds none. `watch`: they
    // are the machine's own, and pages hear when one comes or goes.
    void set_capture_devices(std::shared_ptr<platform::CaptureDevices> devices, bool watch);
    // What a tab's page is recording with now, in words the reader is
    // shown ("Using your camera"); empty when nothing.
    std::string tab_recording(std::size_t index) const;
    // What brings the window to the front when the reader presses one of
    // a page's notices and the page lets it: called with the desktop's
    // token for it (platform::Notifier::Event::activation_token).
    void set_on_raise_window(std::function<void(std::string const& token)> raise);
    // How the window asks the reader for files (platform/FileChooser.h):
    // main gives the desktop's own chooser, a script one that answers as
    // it is told. Without one a file input's chooser does not open.
    using FileChooserFactory = std::function<std::unique_ptr<platform::FileChooser>(platform::FileChoice)>;
    void set_file_chooser(FileChooserFactory factory);
    // Whether a file chooser is open now (for scripts).
    bool file_chooser_open() const;
    // Whether a notice is waiting for its picture to come (for scripts,
    // which wait for it as the reader would).
    bool notices_coming() const;
    // The window's own file chooser, where the desktop has none (for
    // scripts): what it shows — its folder, then " | " and its rows (a
    // folder's name ends with "/", a chosen row is in [brackets]) — or
    // nothing while none is open; whether it is still reading a folder; and
    // the folder the next one opens in.
    std::optional<std::string> builtin_chooser_shows() const;
    bool builtin_chooser_reading() const;
    void set_builtin_chooser_folder(std::string folder);
    // Where the window finds security keys for the pages' Web
    // Authentication requests (auth/Transport.h: the system's, or a
    // test's), and what wakes the window when a request's sheet changes on
    // a ceremony's thread. Unset, a request waits for a key that never
    // comes, as on a machine with none.
    void set_security_key_transport(std::shared_ptr<auth::Transport> transport, std::function<void()> wake = {});
    // For scripts: what the sheet over the tab in front shows (KeySheet::
    // shows; "" with none), where its keyboard is, a button's box by its
    // name, an account's row; whether tab `index` has a request; and how
    // many requests have not yet been told to their pages.
    std::string key_sheet_shows();
    std::string key_sheet_focus();
    std::optional<Rect> key_sheet_button(std::string_view name);
    std::optional<Rect> key_sheet_account(std::size_t index);
    bool tab_has_key_request(std::size_t index) const;
    std::size_t security_key_requests() const;
    // For scripts: the main menu's key settings (ui/KeySettings.h): what
    // they show ("" when closed), where their keyboard is, a button's box by
    // its name or a passkey's row by its index.
    std::string key_settings_shows();
    std::string key_settings_focus();
    std::optional<Rect> key_settings_box(std::string_view name, std::optional<std::size_t> row = std::nullopt);
    // What the reader has said of each site's notifications, by its
    // origin: allowed (true) or blocked. The caller gives what the profile
    // holds and hears, through `changed`, when the reader says something
    // new — to keep it.
    void set_notification_sites(std::map<std::string, bool> sites);
    std::map<std::string, bool> const& notification_sites() const;
    void set_on_notification_sites_changed(std::function<void()> changed);
    // The question the tab in front is asking — the site's name as the bar
    // shows it — or empty; and the reader's answer to it: allowed, blocked,
    // or neither (the bar is closed, and the page may ask again).
    std::string notification_question() const;
    // The question the bar under the toolbar asks, in full: an extension's,
    // for more permissions, or else the page's in front; empty with no bar.
    // The label of its second answer, and the reader's answer to it.
    std::string question() const;
    std::string question_refusal() const;
    void answer_question(std::optional<bool> answer);
    // For scripted runs: the reader has just acted on the window; and every
    // extension that asks for permissions is given this answer at once,
    // acted or not (nothing: the reader is asked again).
    void note_reader_act();
    void plan_access_answers(std::optional<bool> answer);
    // Which answer of the question bar the keyboard is on: "allow",
    // "block", "close", or "none" (for scripts).
    std::string question_focus() const;
    // How much longer a press on the question's "Allow" is taken for one that
    // was meant for what was there before.
    std::chrono::milliseconds question_wait();
    // The words marked misspelled in the rich editor with the focus, in
    // order, joined by spaces (for scripts).
    std::string editor_misspellings();
    void answer_notification_question(std::optional<bool> allowed);
    // The threads the pages' workers run on (bindings/Workers.h), which the
    // caller keeps for longer than the browser and for no longer than the
    // loader: with them a worker never runs on the window's thread, and what
    // it fetches goes through Loader::load_resource on its own. Without them
    // (as unsaid) a worker runs inside run_scripts(), on the scripts' clock:
    // what a script and a golden want. For the pages opened from now on.
    void set_worker_threads(bindings::WorkerThreads* threads);
    // Each tab's page in an engine of its own: a shell that holds that one
    // tab and draws no chrome, which this shell hands what the reader does
    // to the page and takes the page's picture from — so that a page's
    // scripts, styles, layout and paint are nothing this shell does, and a
    // window's thread that calls it is never held by a page. Set before
    // anything is opened; the tabs there are then start again, empty.
    void set_pages_in_engines(bool apart);
    bool pages_in_engines() const;
    // Each engine on a thread of its own, which its page's shell is made,
    // used and ended on: the jobs are handed over and nothing is waited for,
    // and `wake` — called from those threads — says the shell has something
    // to hear, which it does at its next tick() or run_scripts(). Said
    // before set_pages_in_engines.
    void set_page_threads(std::function<void()> wake);
    bool page_threads() const;
    // Whether a page with a thread of its own is in the middle of a turn, or
    // has been handed something it has not come to yet: what a script that
    // waits for its pages asks, since a slow turn says nothing until it ends.
    bool pages_at_work() const;
    // Whether a page that has a thread of its own has its videos shown by a
    // compositor apart from the page's painting (ui/PageCompositor.h), so
    // that their pictures do not wait for the page's scripts: on, unless
    // turned off here — to compare the two. Said before set_pages_in_engines.
    void set_video_layers(bool apart);
    // What makes a page's video into pictures, in place of the machine's
    // video hardware: for a test, which gives a decoder of its own. Said
    // before set_pages_in_engines.
    void set_video_opener(std::function<std::shared_ptr<media::VideoPipeline>(std::string const& codec_id, std::span<std::uint8_t const> codec_private, std::string& error)> opener);
    // Wakes every engine's thread, from any thread and for as long as
    // whoever holds it likes: what a fetch that has its answer calls, and a
    // worker with a word for its page.
    std::function<void()> page_waker() const;
    // The reader's own themes folder. With one set, a download that is a
    // Firefox or Chrome theme (an .xpi, a .crx) is converted into it, offered
    // among the themes from then on, and put on at once; the file itself is
    // saved like any download. Empty (as unsaid): a download is a download.
    // The folder of Sashfold's own wallpapers for the new-tab page (the
    // pictures that ship with it). Not set: the page has none of them.
    void set_wallpapers_directory(std::string directory);
    // The folder of the pictures for its weather, likewise; and what the
    // weather needs asked: an address to fetch plainly, given once, and what
    // came of it (nothing where it failed).
    void set_weather_directory(std::string directory);
    std::optional<std::string> take_weather_question();
    void answer_weather(std::optional<std::string> body);
    void set_user_themes_directory(std::string directory);
    // Where the extensions the reader installs are kept (ext/Store.h): a
    // folder of the profile. Empty (as unsaid): none can be installed.
    void set_extensions_directory(std::string directory);
    // The list itself, for the loader that answers for extensions' own
    // addresses: one object, shared with every page's engine.
    std::shared_ptr<ext::Store> extension_store() const;
    // The extensions' buttons as the toolbar has them for the tab in front,
    // for a test to read: each one's title, with its badge in brackets
    // where it has one, joined by " | ". And a press of the nth.
    std::string extension_buttons() const;
    void press_extension_button(std::size_t index);
    // The extension's popup that is open: its extension's name, the size
    // of its page and where its page begins in the window ("Name 316x120
    // at 660,84"); empty when none is open.
    std::string extension_panel() const;
    // What a script asks of "the page" — its title, its text, its console,
    // a script run in it, where a text is — is asked of that popup while
    // this is on, and of the tab in front otherwise.
    void address_panel(bool on);
    // An extension's side panel: opened or closed for the nth button's
    // extension (false: it has none); what is open, as "<name>: <title>
    // <width>x<height>", empty for none; and whether a script's commands
    // are for its page in place of the tab in front.
    bool toggle_side_panel(std::size_t index);
    std::string side_panel() const;
    void address_side_panel(bool on);
    // Where about:themes reads Firefox's themes from: the add-ons site's
    // search endpoint, unless a harness names a file of the same shape.
    void set_theme_gallery_source(std::string address);
    void resize(int width, int height);
    int width() const;
    int height() const;
    // The display's device px per CSS px. The window's sizes and every
    // coordinate the shell takes are device px; the chrome draws from the
    // theme scaled by this and pages lay out with it. 1 until the window
    // says otherwise.
    void set_scale(float scale);
    float scale() const;

    // --- Input, window coordinates ------------------------------------------
    void mouse_move(int x, int y);
    // A drag from another program over the window (platform::Window's drag
    // events): where it enters with the formats it offers and a way to read
    // them, how it moves, its leaving, its drop — true when the drop was
    // taken. What a drop would do is told through the answer given (the
    // window's answer_drag), whenever it changes.
    using DragReader = std::function<std::optional<std::string>(std::string const& format)>;
    using DragAnswer = std::function<void(platform::Window::DragAction action, std::string const& format)>;
    void drag_enter(int x, int y, std::vector<std::string> const& formats, DragReader read, DragAnswer answer);
    void drag_move(int x, int y);
    void drag_leave();
    bool drag_drop(int x, int y);
    // A page's drag that leaves the window goes on as the desktop's, to any
    // program: `start` hands it over (the window's start_drag; false when it
    // cannot), and drag_out_ended says what that program did with it —
    // "copy", "move" or "none" (the window's DragOutEnded).
    using DragOutStarter = std::function<bool(platform::Window::DragOut const&)>;
    void set_drag_out(DragOutStarter start);
    void drag_out_ended(std::string const& effect);
    // 1 left, 2 middle, 3 right; with the keys held as it went down — Ctrl
    // with a click on a link opens it in a new tab, Shift with a right
    // click shows the shell's menu whatever the page says.
    void mouse_down(int x, int y, int button, platform::Modifiers modifiers = {});
    void mouse_up(int x, int y, int button);
    // Positive scrolls the content up. With Ctrl held the wheel zooms the
    // page under it — away from the reader in — unless the page takes it.
    void wheel(int x, int y, int notches, platform::Modifiers modifiers = {});
    // The content under (x, y) moves by dx, dy device px: a finger's drag,
    // a touchpad's swipe. Positive dy brings what is below into view.
    void scroll_pixels(int x, int y, int dx, int dy, platform::Modifiers modifiers = {});
    void key_down(platform::KeyEvent const& key);
    void text_input(char32_t code_point);
    // An input method's composing text (UTF-8): shown at the caret of the
    // focused field, underlined, until text arrives or focus moves; empty
    // clears it.
    void preedit(std::string const& text);
    // What an input method committed, whole: in a rich editor it ends the
    // composition with that text (compositionend), elsewhere it is typed.
    void commit_text(std::string const& text);
    // The caret's box in the focused field, window coordinates, for an
    // input method to compose beside; nothing when no field has focus.
    std::optional<Rect> text_input_area() const;

    // --- The window's frame, where the shell draws it ---------------------
    // On a display whose compositor draws no title bar (GNOME's, say) the
    // shell carries the window's controls itself: minimize, maximize and
    // close at the tab strip's right end, the empty tab strip as the
    // handle that moves the window, and a band along the edges that
    // resizes it. What the reader asks of the window comes out here for
    // the window to do, one request at a time.
    enum class WindowRequest {
        None,
        Move,
        Minimize,
        ToggleMaximize,
        Close,
        ResizeTop,
        ResizeBottom,
        ResizeLeft,
        ResizeRight,
        ResizeTopLeft,
        ResizeTopRight,
        ResizeBottomLeft,
        ResizeBottomRight,
        // A page's element went full screen, or left it: the whole screen
        // for the window, or its place back.
        EnterFullscreen,
        ExitFullscreen,
    };
    void set_window_controls(bool shown);
    bool window_controls() const;
    WindowRequest take_window_request();
    // For the tests: the site whose the page shown is, where each site has
    // pages of its own (empty until it has a document), and how many pages
    // have been made.
    std::optional<std::string> page_site() const;
    // How many processes the pages of the tabs are in.
    std::size_t page_processes() const;
    // How many pages are shown in frames of other pages: the frames whose
    // documents are another site's than their page's, where those are pages
    // of their own.
    std::size_t framed_pages() const;
    // For tests, what a page that has been taken over might do: ask the
    // window for what is another address's, and say that it is there. The
    // first says what it was given: "storage", "cookies", "permission",
    // "devices", "title", with a space between them.
    std::string given_as(std::string const& address);
    void pretend_to_be_at(std::string const& address);
    // Carets blink as the desktop sets it (platform/CaretBlink.h), steady
    // for a while after each key or click. Off unless a real window turns
    // it on, so scripted runs and their goldens see a steady caret.
    // `fixed` stands in for the desktop's setting (a test's own rate).
    void set_caret_blinks(bool blinks, std::optional<platform::CaretBlink> fixed = std::nullopt);
    // The spell checker (ui/SpellService.h), shared with every page's
    // engine: misspelled words in text fields marked, suggestions on their
    // menu. Null: nothing is checked.
    void set_spell_service(std::shared_ptr<SpellService> spell);
    // Whether this window is the one in front, as the system says: a theme
    // may give the frame of one that is not a color of its own
    // (chrome-background-inactive). In front until told otherwise.
    void set_window_active(bool active);
    bool window_active() const;
    // Whether any of the window can be seen, as far as the system says —
    // not minimized, not wholly covered, not on another desktop. What only
    // moves to be looked at, a theme's pictures, stops while it cannot.
    void set_window_visible(bool visible);
    bool window_visible() const;

    // --- Bookmarks ----------------------------------------------------------
    // The reader's bookmarks as the profile keeps them (bookmarks.json), and
    // a number that moves with every change to them: what the window's loop
    // saves by. restore_bookmarks is false, nothing changed, for a text that
    // is not that file.
    std::string bookmarks_json() const;
    bool restore_bookmarks(std::string_view json);
    std::uint64_t bookmarks_changes() const;
    // Ctrl+D and the star: the page in front goes onto the bar, or, already
    // bookmarked, has its bookmark taken away.
    void bookmark_page();
    // What a bookmarks file of another browser holds, added: how many came.
    std::size_t import_bookmarks_html(std::string_view html);
    // For the page that manages them: the folder the dated copies of the
    // bookmarks are kept in (the profile's), which it lists and puts back
    // from; and the home folder other browsers' own bookmarks, and bookmarks
    // files, are looked for under when the reader opens the page's import
    // view. Unset, as in a script, nothing of the reader's is looked at.
    void set_bookmark_backups_directory(std::string directory);
    void set_bookmark_sources_home(std::string home);
    // The bar as it is shown now: each title in order, a folder's in [ ],
    // then » when some did not fit; empty while the bar is not shown.
    std::vector<std::string> bookmarks_bar_titles() const;
    // How wide each thing shown on the bar is, left to right. For scripts.
    std::vector<int> bookmarks_bar_widths() const;
    // Every bookmark in order: the bar's, then after " ; " the others; a
    // folder as [Name: what is in it], a separator as -. For scripts.
    std::string bookmarks_text() const;
    // What the pointer carries of the bookmarks, by where it would be put
    // if let go now: empty when nothing is pressed, "pressed" before the
    // pointer has moved far enough, then "bar 2" (the bar, before its third
    // bookmark), "[News] 0", "into [News] 3", "tab 1", "new tab", "page" or
    // "nowhere"; " (copy)" after it when a copy would be put there. For scripts.
    std::string bookmark_carry_text() const;

    // --- Navigation ---------------------------------------------------------
    // Address-bar semantics: a URL, or a bare host that tries https first.
    void navigate(std::string const& typed);
    void open(net::Url const& url);
    void open_in_new_tab(net::Url const& url);
    void back();
    void forward();
    void reload();
    // Alt+Home and the toolbar's Home button: the home page in the tab in
    // front — the first of them, the others in tabs behind it — or the
    // new-tab page when the reader has named none.
    void go_home();
    // Stop: what is on its way to the tab in front is let go of — a load
    // asked for, a document coming, the pictures and fonts its page still
    // waits for — and the tab stays on what it shows. The Reload button is
    // this while that tab is loading, and so is Escape.
    void stop();
    // Whether a tab's page is still coming: its tab wears a ring that turns
    // in its icon's place meanwhile.
    bool tab_loading(std::size_t index) const;
    void new_tab();
    void close_tab(std::size_t index);
    // As the reader closes one: a page with something unsaved has them asked
    // first (beforeunload), and the same for the window with all its tabs.
    // The window is then asked to close by take_window_request.
    void request_close(std::size_t index);
    void request_close_window();
    // What pages ask with alert(), confirm() and prompt(); the sheet of the
    // tab in front, null when it asks nothing; a press on one of its
    // controls, by its name (ui/DialogSheet.h).
    PageDialogs& dialogs();
    DialogSheet const* dialog_sheet();
    // What is told beside a field that a form refused, in the page in
    // front; empty when nothing is.
    std::string field_message() const;
    // The picker a control of that page has open (a color's, a date's), as a
    // reader of the screen is told of it; none when none is open.
    std::optional<PickerTold> picker_told() const;
    // The panel of the downloads button: "shut", "open" where the reader has
    // it, "by itself" where a download opened it; and its rows in words.
    std::string downloads_panel_state() const;
    std::string downloads_panel_text() const;
    // What the status bar says of the files on their way; "none" where it is not up.
    std::string download_bar_text() const;
    void press_dialog(std::string_view control);
    void select_tab(std::size_t index);
    // The tab closed last comes back where it stood, with its history; a
    // copy of a tab opens beside it. Neither fetches anything.
    void reopen_closed_tab();
    void duplicate_tab(std::size_t index);

    // Whether a load is under way: queued, on its way from the network, or
    // owing pictures. tick() until it is not is how a caller without a
    // window loads a page.
    bool has_pending_load() const;
    // The same of pages alone: whether one is loading, without what else
    // may be owed a turn (an extension's part with something to hear).
    // What a tab's state is told from.
    bool page_loading() const;
    // Whether there is a step of loading to be done NOW, without waiting —
    // what the window's loop asks, so that it sleeps on its events while a
    // fetch is on its way rather than turning over and over.
    bool load_ready() const;
    // Performs one step of loading; true while there is loading under way.
    bool tick();
    // Whether the tab in front has a load on its way that has not reached
    // it yet: it still shows what it showed.
    bool navigating() const;

    // --- Zoom ---------------------------------------------------------------
    // A page is laid out and drawn at the display's scale times the level
    // the reader has its site at, in percent: Ctrl with plus, minus or zero,
    // Ctrl with the wheel, the main menu. The level is kept by site — every
    // tab on it wears it, and so does the next visit — and shown in the
    // address bar while it is not 100%, where a press puts it back.
    int zoom_percent() const; // of the page in front
    // One step along the levels offered, up (+1) or down (-1); 0 puts the
    // site back at the level every site begins at.
    void step_zoom(int direction);

    // --- Downloads ----------------------------------------------------------
    // A file a page gives that is no page is saved to the downloads folder
    // and listed; the tab stays on the page it shows. A button appears in
    // the toolbar, in the accent while there is a download the reader has
    // not looked at, with the latest files and the way to about:downloads
    // (Ctrl+J), where each can be opened, shown in its folder, downloaded
    // again or taken off the list. The profile keeps the list as
    // downloads.json. A file is opened only at the reader's asking, by the
    // desktop: `opener` hands it over (platform/OpenFile.h) and tells `done`,
    // from any thread, whether the desktop took the request; without one
    // nothing can be opened. A request the desktop did not take is said in
    // the status line at the next tick.
    void set_file_opener(std::function<void(std::string const& path, platform::OpenAs how, std::function<void(bool taken)> done)> opener);
    // Called, on whichever thread, when a download has begun, ended or
    // moved on: a window whose loop sleeps wakes it. And whether a download
    // is on its way or waiting to be tried again, for a script to wait out.
    void set_downloads_wake(std::function<void()> wake);
    bool downloads_busy() const;
    bool downloads_stopping() const; // one of them was told to stop and has not yet
    // For a script, which stands between the downloads and the loader to
    // hold a file up partway or lose its connection: the way downloads are
    // fetched, and the one it is by itself; how often a lost one is tried
    // again; and how long the list waits before it is drawn again for the
    // bytes that have arrived.
    void set_download_fetch(DownloadManager::Fetch fetch);
    DownloadManager::Fetch download_fetch();
    void set_download_retries(int count, int first_wait_ms);
    static void set_downloads_refresh_ms(int milliseconds);
    // The list, latest first, by name, joined by " | "; one that failed in
    // (parentheses), one that is not whole with its state in [brackets].
    // For scripts.
    std::string downloads() const;
    // Whether a download has arrived that the reader has not looked at:
    // what the toolbar's button says in the accent.
    bool downloads_news() const;

    // --- What the address bar offers, and searching --------------------------
    // As the reader types into the address bar a list opens under it: what
    // Enter would do, then the open tabs, bookmarks and visited pages that
    // answer what was typed; the beginning of an address they go to is
    // written out for them, selected. Words that are no address are a
    // search, sent to the engine the reader chose — none is chosen for them:
    // until one is, a search opens about:search, where one is. The choice
    // is kept in the profile's settings.json.
    // The rows as shown, each "kind: title — detail", the chosen one in
    // [brackets], joined by " | "; empty while the list is shut (for scripts).
    std::string address_suggestions() const;
    // Whether an address written out for the reader has its connection
    // opened as it is offered, as other browsers do: on, unless turned off —
    // by a script, which reaches for no network of its own accord.
    void set_preconnects(bool on);
    // The name of the search engine chosen; empty for none.
    std::string search_engine_name() const;

    // --- History ------------------------------------------------------------
    // Every page gone to is kept, with when and what it is called, for
    // ninety days (ui/History.h): about:history lists and searches the
    // visits and clears browsing data by how far back it goes — Ctrl+H,
    // Ctrl+Shift+Delete, the main menu — and the address bar suggests from
    // them. The profile keeps it as history.json.
    void open_history();
    // The addresses history would suggest for what has been typed, best
    // first, joined by " | " (for scripts).
    std::string history_suggestions(std::string const& typed, std::size_t limit = 5) const;
    // The time in the world: seconds since the epoch, and what a moment of
    // it is on the reader's own calendar and clock. The system's unless
    // set; a script gives its own, so that its visits are when it says.
    void set_time_source(std::function<std::int64_t()> unix_now, std::function<WallTime(std::int64_t)> local_time);

    // --- The profile's files ------------------------------------------------
    // What the shell keeps between runs beside the session, the bookmarks
    // and the pages' storage, each a file of the profile by its name
    // ("zoom.json", "history.json", "settings.json", "downloads.json"): the text it holds now, read back at the next start —
    // false, nothing changed, for a text that is not that file — and a count
    // that moves when it has changed and is to be written.
    static std::vector<std::string> profile_files();
    std::string profile_file(std::string_view name) const;
    // For a file that may be long, what makes its text and may be called
    // on any thread, for as long as whoever holds it likes: the profile's
    // writer then makes the text itself. Null for the others.
    std::function<std::string()> profile_file_maker(std::string_view name) const;
    bool restore_profile_file(std::string_view name, std::string_view text);
    std::uint64_t profile_file_changes(std::string_view name) const;

    // --- Containers ---------------------------------------------------------
    // A container keeps a set of tabs apart from the rest: its own cookie
    // jar (the loader's) and its own web storage, so a site opened in one
    // never sees what it set in another. The default container has no
    // name. The shell offers the containers it was given, in order; a tab
    // shows its container's colour along its top edge.
    //
    // The name is what a container's cookies, storage and tabs are filed
    // under, and it never changes. What the reader sees is its title (the
    // name, until it is renamed), so renaming one moves nothing. The number
    // is the container's for good, never given to another: extensions name
    // a container by it (Firefox's cookieStoreId, "firefox-container-<n>").
    // The icon is one of Firefox's names for a container's icon.
    struct Container {
        std::string name;
        Color color;
        std::uint32_t id = 0; // 0: not numbered yet (set_containers numbers it)
        std::string title; // empty: the name
        std::string icon; // empty: "fingerprint"
        std::string const& shown() const { return title.empty() ? name : title; }
        bool operator==(Container const&) const = default;
    };
    // `next_id` is the least number a new container may be given (0: one
    // past the greatest in use).
    void set_containers(std::vector<Container> containers, std::uint32_t next_id = 0);
    // For a test: a question (ui/PageAsks.h) put by the page in front, as a
    // page that was taken over might put it.
    void have_page_ask(std::vector<std::uint8_t> ask);
    std::vector<Container> const& containers() const;
    std::uint32_t containers_next_id() const;
    // The icons a container may have, by Firefox's names, the default first.
    static std::span<std::string_view const> container_icons();
    // The containers as the profile keeps them, in containers.json:
    // {"next": 5, "containers": [{"id": 2, "name": "Work", "color":
    // "#f59e0b", "title": "Job", "icon": "briefcase"}, …]}, in order. A
    // title is there once a container was renamed. `next` is the least
    // number a new container is given. The file of an earlier build is the
    // list alone, with names and colors: its containers have no numbers
    // (set_containers numbers them in order).
    static std::vector<Container> containers_from_json(std::string_view text, std::uint32_t* next = nullptr);
    static std::string containers_to_json(std::vector<Container> const& containers, std::uint32_t next);
    // A new tab in the container named (the default when the name is
    // empty); Ctrl+Shift+E opens one in the container after the active
    // tab's, round to the default.
    void new_tab_in(std::string const& container);
    std::string const& active_container() const;
    // A private tab (Ctrl+Shift+N): its cookies, what its sites store and
    // its cache are kept in memory, apart from every other tab's; its pages
    // go into no history and it is no part of the session. The private tabs
    // share those, and the last of them closing ends them.
    void new_private_tab();
    bool tab_private(std::size_t index) const;

    // --- The command palette ------------------------------------------------
    // Ctrl+Shift+P: every command the shell has — the tabs to switch to,
    // the containers to open a tab in, the themes to put on — in one
    // list over the page, narrowed word by word as the reader types, the
    // arrow keys moving along it, Enter running the highlighted one and
    // Escape closing it with nothing done.
    void open_palette(std::string const& query = {});
    bool palette_open() const;
    // The highlighted command's label; "" when the palette is closed or
    // nothing matches what was typed.
    std::string palette_selection() const;
    // The themes the palette offers, each by name and file: choosing one
    // puts it on at once and leaves its file for the host to take, so the
    // window can keep it for the next start.
    struct ThemePreset {
        std::string name;
        std::string path;
    };
    void set_theme_presets(std::vector<ThemePreset> presets);
    std::optional<std::string> take_theme_request();

    // Hardware video decoding, a switch in the main menu: on, pictures are
    // decoded by the graphics driver where it can; off, by the processor
    // (media/FrameDecoder.h says what that means for each codec). It is one
    // of the settings, as the menu's Global Privacy Control switch is.
    bool hardware_video_decoding() const;

    // --- Settings -----------------------------------------------------------
    // What the reader has set (ui/Settings.h) is one store, kept in the
    // profile's settings.json (profile_file) and shown and changed on
    // about:settings — Ctrl+comma, the main menu. What a setting does inside
    // the window is done here as it changes; what it does outside — the
    // filter lists the loader reads, the update check — is the host's, which
    // looks at settings() when settings_changes() has moved.
    void open_settings();
    // What the settings have the browser let go of as it closes — history,
    // cookies with what sites stored, the cache — is let go of now: called
    // by the host as its window closes, before the profile is written, and
    // at a start, for a run that was ended without closing.
    void clear_for_close();
    Settings settings() const;
    std::uint64_t settings_changes() const;
    // The desktop's own look has changed (platform/Appearance.h): pages
    // whose colors and motion are left to it follow. Called on the window's
    // thread.
    void desktop_appearance_changed();
    // The files of the theme a build ships and of the one that is on: a
    // theme is kept by its file, and the shipped one by none.
    void set_theme_files(std::string shipped, std::string now);
    // What the settings page says and cannot know: the profile's folder
    // (empty: nothing is kept), the filter lists read with how many rules
    // each holds and the folder they came from, and whether the update
    // check may run at all in this run.
    void set_profile_folder(std::string folder);
    void set_filter_lists(std::vector<std::pair<std::string, std::size_t>> lists, std::string folder);
    void set_updates_available(bool available);
    // The languages the system is set to, as language tags, the likeliest
    // first: what pages are asked for until the reader's settings name
    // their own (net::set_languages is told either way).
    void set_system_languages(std::vector<std::string> languages);
    // The proxy settings the system itself has (net::
    // proxy_config_from_environment): what the reader's "use the system's"
    // stands for. A browser that is never told goes direct there.
    void set_system_proxy(net::ProxyConfig config);
    // Proxy settings that stand in place of the reader's until they are
    // taken back with nothing: what the browser was started with (--proxy).
    void set_proxy_override(std::optional<net::ProxyConfig> config);
    // Counts the changes the settings page made to the containers; and the
    // containers taken away since last asked, whose cookies the host drops.
    std::uint64_t containers_changes() const;
    std::vector<std::string> take_removed_containers();

    // --- Menus --------------------------------------------------------------
    // A right click, the Menu key or Shift+F10 opens a menu for what is
    // under the pointer — a link, a picture, a selection, a field, the
    // page; a tab; the address bar — and the button at the toolbar's right
    // end opens the window's main menu. The page hears `contextmenu`
    // first and may keep the shell's menu away; Shift with the click shows
    // it regardless. The arrow keys move along a menu and into a submenu,
    // Enter runs the highlighted item, Escape closes the innermost menu,
    // and a press anywhere else closes them all and does nothing more.
    bool menu_open() const;
    // The innermost open menu's items in order, joined by " | ": a
    // separator as "-", an item that cannot be chosen in parentheses, a
    // checked one after "*", one that opens a submenu before ">". Empty
    // when no menu is open.
    std::string menu_text() const;
    // The labels of the innermost open menu of the shell's own, a row each
    // (a separator's is "-"): for a test that asks which rows are shown.
    std::vector<std::string> menu_labels() const;
    // Chooses the first item with this label that can be chosen, innermost
    // menu first: runs it, or opens its submenu. False when there is none.
    bool choose_menu_item(std::string const& label);
    void open_main_menu();
    bool main_menu_open() const; // and not another menu, or a page's picker

    // --- Storage ------------------------------------------------------------
    // Every page's localStorage — an area per container and origin, kept
    // by the shell across the pages that share it — as JSON, the way the
    // profile keeps it between runs, and read back; and a count that moves
    // with every change a page makes, so a host writes it when it has.
    std::string storage_json() const;
    bool restore_storage(std::string_view json);
    std::uint64_t storage_changes() const;
    // Where every page's IndexedDB databases are written — the profile's
    // storage folder, one folder per origin and container beneath it, each
    // database a file in its indexeddb folder, written as each transaction
    // that changed it commits and read back when a page opens it. Empty (the
    // default) keeps them in memory for as long as the shell runs. Set
    // before the first page asks for one.
    void set_storage_directory(std::string directory);
    // Lets go of the databases held in memory, so that the next page to open
    // one reads it from its file, as the next run would. Pages open now keep
    // what they hold.
    void forget_indexed_db();

    // --- Sessions -----------------------------------------------------------
    // The open tabs — each history entry's URL, title and scroll position,
    // which entry each tab is on, and which tab is active — as JSON, the
    // way the shell keeps a session between runs. Deterministic: the same
    // session serializes the same, so a host writes it when it changes.
    std::string session_json() const;
    // Opens the tabs a session_json() described in place of the current
    // ones. Every entry comes back with its title and scroll position; a
    // page is fetched again the first time its tab is shown (the active
    // tab's at once, queued like a navigation), never all at start. False
    // when the text is not a session, and nothing changes then.
    bool restore_session(std::string_view json);

    // --- Scripts ------------------------------------------------------------
    // Runs every timer due on any tab's page and brings the active tab's
    // styles and layout up to date with what its scripts changed; true
    // when something ran. The window loop and the replay call it after
    // input, and again when next_timer_ms has elapsed.
    bool run_scripts();
    // Milliseconds until the earliest pending timer of any tab; nullopt
    // when none is pending.
    std::optional<double> next_timer_ms() const;
    // Between two tasks of a page that is not loading: what its scripts left
    // behind is collected, if there is enough of it to be worth the marking
    // (js::Heap::collect_if_grown). The engines do this when a page has gone
    // quiet; without it a page's garbage stands until an allocation happens
    // to pass the heap's threshold, which for a page that has finished its
    // work is never.
    void shed_quiet_memory();
    bool has_memory_to_shed() const;
    // The clock the pages' timers run on, in ms; wall time unless set. The
    // replay gives a virtual one so a timer fires when the script says.
    void set_clock(std::function<double()> now);
    // The clock a host keeps itself has jumped, as a replay's does: a page
    // on a thread of its own, asleep until its next timer was due by the
    // clock as it stood, looks again now.
    void clock_moved();
    // The local time the new-tab page opens on; the OS's unless set. The
    // replay gives a fixed one so the page is the same on every machine.
    void set_wall_clock(std::function<WallTime()> now);
    // The active page's console output, one line per call, oldest first.
    std::string console_text() const;
    // Runs a script in the active page's realm, as a tool driving the
    // browser does (WebDriver's Execute Script), then brings the page up to
    // date; false when the page has no realm to run it in.
    bool run_page_script(std::string const& source);
    // The same, with what the script comes to — a promise's outcome once it
    // has one — handed as JSON to `done`, on the page's thread.
    bool run_page_script(std::string const& source, std::function<void(std::string const& json)> done);

    // --- Output -------------------------------------------------------------
    Bitmap const& frame(); // paints when something changed
    // The frame as layers for a compositor (gpu/FramePlan.h) and not as one
    // picture: the shell's own drawing with the page's place left open, and
    // under it the page's pictures as its engine painted them, each where
    // it shows now — so a page that scrolls, or paints, costs the shell no
    // painting. Asked for by a window that draws layers (set_layered, once,
    // before the first frame); frame() then gives the plan put together in
    // software, which is the same picture to within the rounding of what
    // is laid over the page. Every plan asked for is taken to be shown.
    void set_layered(bool layered);
    bool layered() const;
    gpu::FramePlan const& frame_plan();
    bool needs_paint() const;
    // What of frame() was painted since this was last asked; nothing: it may
    // differ anywhere. For a window that presents pictures, each time it does.
    std::optional<Rect> take_frame_change();
    Profile const& profile() const; // what the shell has done so far, counted and timed
    // What the shown page's scripts have cost since the page was made, in
    // milliseconds: the time inside the engine, every entry from the host
    // with its microtasks, and of that what went to parsing, compiling and
    // collecting garbage — what is left is the scripts running. With the
    // collections counted, the longest of them, and what the last one
    // found live. All zero for a page with no realm.
    struct EngineAccount {
        double engine_ms = 0;
        double parse_ms = 0;
        // Of parse_ms: the function bodies the first parse let go of,
        // parsed at their first call (lazy parsing), and their time.
        std::size_t bodies_parsed_late = 0;
        double late_parse_ms = 0;
        // Not in parse_ms: the scripts parsed off the page's thread as they
        // arrived, that parsing's time there, and what the page waited.
        std::size_t programs_parsed_ahead = 0;
        double parse_ahead_ms = 0;
        double parse_ahead_wait_ms = 0;
        double compile_ms = 0;
        double gc_ms = 0;
        double gc_longest_ms = 0;
        std::size_t collections = 0;
        std::size_t live_cells = 0;
        std::size_t live_bytes = 0;
        std::size_t functions_compiled = 0;
        // Code blocks given machine code (the script engine's baseline
        // compiler) and what making it took, inside engine_ms.
        std::size_t blocks_compiled_to_machine = 0;
        double machine_compile_ms = 0;
        // Under SASHFOLD_VM_PROFILE=1: the run loop's own time and the
        // natives' (built-ins and bindings), each net of the other.
        double vm_ms = 0;
        double natives_ms = 0;
        // What the inline caches answered and had to look up.
        std::uint64_t ic_hits = 0;
        std::uint64_t ic_misses = 0;
        double run_ms() const
        {
            double const rest = engine_ms - parse_ms - compile_ms - gc_ms;
            return rest > 0 ? rest : 0;
        }
    };
    EngineAccount engine_account() const;
    platform::Cursor cursor() const;
    std::string window_title() const;

    // --- Inspection (tests and --script) ------------------------------------
    std::size_t tab_count() const;
    std::size_t active_tab() const;
    std::string tab_title(std::size_t index) const; // as the strip shows it, before any cutting
    std::size_t closed_tab_count() const; // how many Ctrl+Shift+T could bring back
    bool tab_pinned(std::size_t index) const; // an icon alone, among the strip's first
    net::Url const* current_url() const;
    HistoryEntry const* current_entry() const;
    bool can_go_back() const;
    bool can_go_forward() const;
    std::string const& address_text() const;
    bool address_focused() const;
    // The address bar's selection, from and to in bytes of address_text()
    // (both the caret when nothing is selected): what the accessibility
    // bridge says of it.
    std::pair<std::size_t, std::size_t> address_selection() const;
    // The toolbar stop the keyboard is on: "back", "forward", "reload",
    // "address", "star", "reader", "menu", or "" while the page has it.
    std::string chrome_focus_name() const;
    // What the address bar says of the connection of the page in front:
    // "none", "secure", "dot" (not secure, the dot alone) or "Not secure"
    // (the dot with the words). For scripts.
    std::string site_mark_text() const;
    std::string status_text() const;
    std::string page_title() const;
    // The laid-out text: each line of the page as it was broken, with a
    // line break after it. (A sentence the page wraps over two lines is
    // not one run of this text: look for a part of it that fits on a line.)
    std::string page_text() const;
    std::string page_html() const; // the page's document as its scripts left it, serialized
    std::string layout_text() const; // the page's fragment tree, one box per line (as --dump-layout prints it)
    std::size_t blocked_requests() const; // refused by the loader's blocklists, this session
    std::size_t pictures() const; // the active page's pictures decoded so far
    // For a host on a virtual clock, faster than video pictures are made:
    // waits (real time, at most `timeout_ms`) until the active page's videos
    // show the frames due now, and takes them up.
    void settle_video(double timeout_ms);
    int scroll_y() const;
    // How far the innermost box that scrolls under a window point has had
    // its content moved, in CSS px; zero when the point is in no such box.
    std::pair<int, int> box_scroll_at(int x, int y) const;
    std::optional<net::Url> link_at(int x, int y) const;
    // The page's first box whose element has this aria-label: its center in
    // the window, and what its aria-checked says.
    struct Labeled {
        int x = 0;
        int y = 0;
        std::string checked;
    };
    std::optional<Labeled> find_labeled(std::string const& label) const;
    // The window-coordinate center of the first text run containing `text`,
    // or, with `nth`, of the one that many such runs after it.
    std::optional<std::pair<int, int>> find_text(std::string const& text, std::size_t nth = 0) const;
    ChromeLayout chrome_layout() const;

    // --- Forms (tests and --script) -----------------------------------------
    // Focuses the first control with this name; false when there is none.
    bool focus_control(std::string const& name);
    // The current value of the first control with this name.
    std::optional<std::string> control_value(std::string const& name) const;
    // The focused control's name, or "" when focus is elsewhere.
    std::string focused_control_name() const; // its name, else its id
    std::string focused_element_id() const; // the focused element's id, in whichever frame it is
    // The page's focused element, in its own document or a frame's (its
    // document() says which); null when nothing in the page has the focus
    // or a toolbar control has it. In a shell whose pages are in engines,
    // asked of the engine's Browser, on the engine's thread.
    dom::Element const* focused_element() const;
    // Moves the focus to an element of the page in front as an assistive
    // tool or the keyboard does (HTML §6.6.4 focusing steps): shown, its
    // events fired, scrolled into view; a delegatesFocus host gives it to
    // its delegate. False when the element is no focusable area of the page.
    bool focus_element(dom::Element const& element);
    // focus_element on the page's element with this id (the --script
    // handle; in a shell whose pages are in engines, done in the engine).
    bool focus_element_with_id(std::string const& id);

    // --- Selection (tests and --script) -------------------------------------
    // The selected page text, lines separated by newlines; "" when none.
    std::string selected_text() const;
    // Selects the first occurrence of `text` within one run; false when none.
    bool select_text(std::string const& text);

    // --- Find in page (tests and --script) ----------------------------------
    // "3 of 12", "No matches", or "" when the find bar is closed or empty.
    std::string find_status() const;
    // Shows the current page in reader mode, or leaves it.
    void toggle_reader();
    // Keyboard link-hints: how many labels are showing (0 when they are not).
    std::size_t hint_count() const;
    // Devtools: inspects the element of the first run containing text; the inspected
    // element as "tag#id.class" ("" when none).
    bool inspect_text(std::string const& text);
    std::string inspected_summary() const;

    // Splits off the process that the processes of the web's pages come from
    // (platform/linux/PageProcess.h): with one thread running, before anything
    // of the reader's has been read. `readable`: what they may read beside the
    // system's own files. False where there are none to be had.
    static bool split_off_pages(std::vector<std::string> readable);

private:
    struct Impl;
    static void be_pages(platform::MessagePipe& pipe); // what such a process does
    // What an engine's shell is made with (Browser.cpp): one tab's page.
    struct PageOnly;
    explicit Browser(PageOnly const&);
    std::unique_ptr<Impl> m_impl;
};

}
