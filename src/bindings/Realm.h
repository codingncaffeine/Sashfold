#pragma once

// The page's realm: one script engine per document, the window it runs
// in, the DOM it sees, and the event loop that drives it. The bindings are
// hand-written (WebIDL codegen comes later): each Web API object is a host
// object whose natives reach the tree behind it, and every node has at
// most one wrapper, cached on the node (ADR 0001).
//
// The host — the shell, --render, the test runners — makes a Realm over
// a document before parsing it, hands the realm to the parser as its
// ScriptRunner, calls document_parsed() when the parser is done, and then
// pumps run_pending() on the clock it gave. What a script changes is
// counted in mutation_count(): the host re-styles and re-lays out when it
// moves. Everything a script asks of the page that the engine cannot
// answer from the tree alone — a box's size, a control's live value,
// where to navigate — goes through HostHooks, each optional.

#include "bindings/Away.h"
#include "css/ComputedStyle.h"
#include "css/LengthMath.h"
#include "dom/Dom.h"
#include "dom/Forms.h"
#include "html/TreeBuilder.h"
#include "js/Interpreter.h"
#include "layout/ScrollSnap.h"
#include "net/Csp.h"
#include "net/Http.h"
#include "net/PostedForm.h"
#include "net/Url.h"
#include "net/WebSocket.h"
#include "platform/Audio.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <limits>
#include <optional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold {
class Bitmap; // core/Bitmap.h
}

namespace sashfold::fs {
class Storage;
}
namespace sashfold::idb {
class Databases; // storage/IndexedDb.h
}

namespace sashfold::auth {
struct Request; // auth/Client.h
struct Outcome;
}

namespace sashfold::media {
class VideoPipeline; // media/VideoPipeline.h
}

namespace sashfold::platform {
class CaptureDevices;
}

namespace sashfold::bindings {

class WorkerThreads; // Workers.h
struct OpenerLink; // a window opened by a page and its opener, on two threads (Opener.cpp)
class WorkerRuntime; // a worker's side of itself, private to the bindings

// A border box in page coordinates (CSS px), as last laid out.
struct LayoutBox {
    float x = 0;
    float y = 0;
    float width = 0;
    float height = 0;
    // The used padding of an element's own box (percentages resolved against
    // its containing block); 0 for a box of runs.
    float padding_top = 0;
    float padding_right = 0;
    float padding_bottom = 0;
    float padding_left = 0;
    // Where the box is seen when it, or a box around it, is drawn through
    // a transform: the bounds of what the transforms make of the box
    // above, as x, y, width and height in page coordinates — what a client
    // rectangle is (CSSOM View §7). Unset when nothing transforms it.
    std::optional<std::array<float, 4>> seen = std::nullopt;
    // A box broken across columns: each piece's border box (x, y, width,
    // height in page coordinates), which getClientRects lists one by one;
    // empty for a box in one piece.
    std::vector<std::array<float, 4>> pieces = {};
    // A box broken into pieces: its width and height as one box, before the
    // breaks (what its scroll size is measured in, as engines that ship do).
    std::optional<std::array<float, 2>> whole = std::nullopt;
    // What its anchor functions came to (css/LengthMath.h); null when it asked none.
    std::shared_ptr<css::AnchorResult const> anchored = nullptr;
};

// A box that scrolls (CSSOM View §6): how far its content is moved now and
// how far it can be on each axis, in CSS px.
struct ElementScroll {
    float x = 0;
    float y = 0;
    float range_x = 0;
    float range_y = 0;
    // The least offsets, zero or below, of one scrolled back from where its
    // content starts.
    float least_x = 0;
    float least_y = 0;
    // How far the content of one that scrolls reaches past it along an axis
    // it only clips: part of its scrollWidth or scrollHeight all the same.
    float clipped_x = 0;
    float clipped_y = 0;
    // Whether the box scrolls; one that does not reports where its content
    // reaches past it (its scrollWidth and scrollHeight), at offset 0.
    bool scrolls = true;
};

// The picture a <video> element shows now — the frame due at its playback
// position — for the painter. The bitmap stays the same object from frame
// to frame while the video's size holds and is written again in place:
// `shape` moves with a new bitmap (a new size, so lay out again), `frames`
// with every frame written (paint again).
//
// Where the host shows video itself (HostHooks::video_layers) `layer` is
// where the pictures come from, by their own clock: the bitmap then says
// only how large the picture is, the page's painting leaves its place
// open, and a new frame is nothing for the page to paint.
struct VideoFrame {
    dom::Element const* element = nullptr;
    std::shared_ptr<Bitmap const> bitmap;
    std::uint64_t shape = 0;
    std::uint64_t frames = 0;
    std::shared_ptr<media::VideoPipeline> layer = nullptr;
    // A canvas's picture and not a video's: the drawing it shows now, which
    // a host may lay over the page itself (its every new drawing is then
    // nothing for the page to paint).
    bool canvas = false;
};

// A media element as its controls show it (HTML §4.8.11.13 "user
// interface"): where it plays, how far it has come and how loud.
struct MediaStatus {
    bool paused = true;
    bool ended = false;
    bool seeking = false;
    bool waiting = false; // playing, but with nothing yet to play
    bool muted = false;
    bool failed = false;
    bool has_video = false;
    bool fullscreen = false; // the element is the document's full screen one
    double position = 0;
    double duration = std::numeric_limits<double>::quiet_NaN();
    double volume = 1;
    double rate = 1;
    std::vector<std::pair<double, double>> buffered;
    bool operator==(MediaStatus const&) const = default;
};

// What a reader does with a media element's controls: each as the user
// agent's own steps, which a page's script cannot have replaced, and with
// the activation a click or a key gives.
enum class MediaAction {
    TogglePlay, // play when paused or ended, else pause
    SeekTo, // value: seconds
    SeekBy, // value: seconds, either way
    ToggleMute,
    SetVolume, // value: 0 to 1 (unmutes)
    SetRate, // value: the playback rate
    ToggleFullscreen, // the element full screen, or out of it when it is
};

// A web storage area: the items in insertion order (key(n) counts on
// it), and a count that moves with every change made to them. An area a
// host gives is shared by every page of its origin, and those pages may be
// on threads of their own: whoever reads or changes an area holds
// storage_areas_mutex() while it does.
struct StorageArea {
    std::vector<std::pair<std::string, std::string>> items;
    std::uint64_t changes = 0;
    // Set where the area is a page's own copy of one kept elsewhere: asked,
    // without the lock, before a change is made here, and the change is not
    // made when it says no. A key and a value, a key alone that is removed,
    // or no key where all of it is cleared; and the changing document's URL.
    std::function<bool(std::optional<std::string> const& key, std::optional<std::string> const& value, std::string const& url)> ask_first;
};
std::mutex& storage_areas_mutex();

// Makes one change to an area, whose lock the caller holds: `key` given
// `value`, removed where there is no value, or everything cleared where there
// is no key. `old` is what the key had. What a site may keep is held to,
// unless `limited` is false.
enum class StorageChange { None, Made, NoRoom };
StorageChange change_storage(StorageArea& area, std::optional<std::string> const& key, std::optional<std::string> const& value,
    std::optional<std::string>& old, bool limited = true);
// The documents over an area hear of a change that a document elsewhere made,
// as a storage event, each on its own thread.
void storage_changed_elsewhere(StorageArea const& area, std::optional<std::string> const& key, std::optional<std::string> const& old_value,
    std::optional<std::string> const& new_value, std::string const& url);

// A document a frame is inside, for the framing rules: its URL without the
// fragment (about:srcdoc for an srcdoc document) and the URL of its origin.
struct FrameAncestor {
    std::string address;
    net::Url origin;
    bool opaque = false; // that origin is no one's: a sandboxed document's
    bool downloads = false; // its sandbox, if it has one, lets it download
};

// Whether a file may be saved for a frame inside these documents: neither
// their sandboxes nor the iframe's own keep downloads back.
bool frame_may_download(dom::Element const& iframe, std::vector<FrameAncestor> const& ancestors);

// An iframe's document as the host found it, once the framing rules let it
// through: its bytes and their type, the URL it has, the URL of its origin
// (an srcdoc document's is its parent's), whether the bytes are srcdoc text
// rather than a response to decode, its Content Security Policy, and the
// HTTP status it came with (200 for one never fetched): an object shows its
// fallback for an error status, where an iframe shows the error page.
class SessionHistory;

struct FrameDocument {
    std::vector<std::uint8_t> bytes;
    std::string content_type;
    net::Url url;
    net::Url origin;
    bool srcdoc = false;
    bool made_for_media = false; // the page around a text, a picture, a film (the bindings say)
    std::optional<net::ContentSecurityPolicy> policy;
    int status = 200;
    double late_by = 0; // how long until it comes, as net::FetchResult::late_by
    std::string refresh = {}; // its Refresh header
    std::string permissions_policy = {}; // its Permissions-Policy header, a repeated one joined with commas
    // Which opaque origin it is, when `origin` is opaque and is one a
    // document already has (the bindings say, not the host); 0 is a new one.
    std::uint64_t opaque_origin = 0;
    // Not zero: the document is another site's, and the host's window has
    // kept it under this number for a page of its own, in that site's
    // process. Nothing of it is here: the frame shows a stand-in, an empty
    // document of an origin of its own, and the page that has the real one
    // is reached over a link (HostHooks::frame_went).
    std::uint64_t handed = 0;
};

// Where an <img>'s picture stands, as the host that fetches it knows: it
// names none, it is on its way, it was had, or it could not be had or
// read (HTML §4.8.4's image request states, as `complete` asks for them).
enum class ImageState : std::uint8_t { None, Pending, Available, Broken };

// An <img>'s decoded picture as the host holds it, with where its bytes
// came from: the URL its redirects ended at, and the response's
// Access-Control-Allow-Origin and Access-Control-Allow-Credentials values.
// A canvas that draws it judges from these whether the picture is
// CORS-same-origin; with `from` unknown it counts as another origin's.
struct HostPicture {
    std::shared_ptr<Bitmap const> bitmap;
    std::optional<net::Url> from;
    std::string allow_origin;
    bool allow_credentials = false;
};

// The steady clock as a script may read it, in milliseconds: coarsened to
// 100 µs, the resolution HR-Time's "coarsen time" asks of a context that
// is not cross-origin isolated (none is, here). A finer clock in a process
// that writes machine code makes cache-timing attacks practical
// (js-JIT-DESIGN.md §7). What `now` is when a host gives none.
double coarse_clock_ms();

// A page that is an extension's own (bindings/Extension.cpp): who the
// extension is, as its scripts may ask.
struct ExtensionContext {
    std::string id;
    std::string base_address; // "chrome-extension://<id>/"
    std::string redirect_address; // where a sign-in it starts is sent back to (identity.getRedirectURL)
    std::string manifest_json; // its manifest as plain JSON
    std::string ui_locale; // "en-US"
    bool private_tab = false;
    bool private_allowed = false; // the reader let it into private tabs
    bool background = false; // its background, not a page the reader sees
    bool content = false; // its scripts in a page of the web: the part of the API such a script has
    bool service_worker = false; // a background that its manifest calls a service worker
    bool user_script = false; // a world for user scripts: messages to the extension, and nothing else
    bool alone = false; // and one that has no part of the API
    // What a page of its is shown as, for extension.getViews: "tab", "popup",
    // "sidebar", or empty for one shown nowhere; and the tab it is in.
    std::string view;
    std::uint64_t tab = 0;
    bool testing = false; // a harness listens: its scripts have the test API
};

// The host's answer to one call of the extension API: a result as JSON, or
// the words of an error.
struct ExtensionAnswer {
    std::string json = "null";
    std::string error;
    // Set: the answer comes later, as the "reply" event of this number
    // handed to Realm::extension_event.
    std::uint64_t pending = 0;
};

// How a document is navigated by its page.
// What became of the tab's history (bindings/SessionHistory.h).
enum class HistoryChange : std::uint8_t { Pushed, Replaced, FramePushed, FrameReplaced, StepsDropped };

struct NavigationManner {
    bool script = false; // by its Location, at a script's ask
    bool form = false; // a form's submission
    bool reload = false; // location.reload()
    // In the place of the history entry there, as location.replace() asks and
    // as a move to the address the document has already is made.
    bool in_place = false;
    bool no_referrer = false;
    std::string referrer_policy = {}; // the element's that asks, if it has one
    // For the host: the referrer those come to, empty for none. Given: the
    // page that asks is another's, which has said what it gives.
    std::string referrer = {};
    bool referrer_given = false;
};

// A notification a page asks to be shown (bindings/Notifications.cpp): what
// of it the desktop is told.
struct NotificationRequest {
    std::string title;
    std::string body;
    std::string tag; // one with the same tag, of the same site, is replaced
    // The picture the page gave it (NotificationOptions.icon), resolved
    // against the document's base; empty for none. The host fetches it as
    // the document's own picture would be and shows the notice once it has
    // come — or has failed: a notice is never held back for its picture.
    std::string icon;
    bool require_interaction = false;
    bool silent = false;
};

// What the page's host provides to its scripts. Every hook is optional;
// a missing one answers with the least surprising nothing (no box, the
// attribute's value, no navigation).
// What a page puts on the clipboard or is pasted: any of the three.
struct ClipboardItems {
    std::string text;
    std::string html;
    std::vector<std::uint8_t> png = {}; // a picture: clipboardData's file "image.png"
};

class Realm;

// The points of a frame's document the page's host is told of
// (HostHooks::frame_point): before the first of its scripts runs, once its
// tree is whole, once it has loaded, and when it is gone — its frame closed, or gone on to
// another document.
enum class FramePoint : std::uint8_t { Start, Read, End, Gone };

// The frame a fetch is being asked for, while a frame's realm asks the
// page's host for one: the element the frame is in. Null while the page's
// own document asks.
dom::Element const* asking_frame();

// The bytes of a script, and its Content-Type (empty when it had none).
struct FetchedScript {
    FetchedScript(std::string source, std::string type = {})
        : bytes(std::move(source))
        , content_type(std::move(type))
    {
    }
    std::string bytes;
    std::string content_type;
};

// What a page asks the reader for (HostHooks::ask_capture), and what it is
// using of it (HostHooks::capture_changed).
struct CaptureAsk {
    bool camera = false;
    bool microphone = false;
    bool display = false; // a screen, for this once
    std::weak_ptr<bool const> asker; // gone with the document that asks
};
struct CaptureUse {
    bool camera = false;
    bool microphone = false;
    bool display = false;
    bool operator==(CaptureUse const&) const = default;
};

struct HostHooks {
    // HTML's cross-origin isolated capability (COOP + COEP): the realm
    // shows SharedArrayBuffer, says so in crossOriginIsolated, and may post
    // shared memory to the agents of its cluster.
    bool cross_origin_isolated = false;
    // A classic script's source for <script src=…>, fetched on the page's
    // behalf, with the type it came as; nullopt when it cannot be had. The
    // guard is the page's policy's say on the URL and on every redirect
    // hop: a host honours it before any request leaves.
    std::function<std::optional<FetchedScript>(net::Url const&, net::RequestGuard const&)> fetch_script;
    // A request a script makes — fetch(), XMLHttpRequest, a module graph —
    // carried out on the page's behalf: the method, headers and body as
    // given, cookies only when the request allows them, the guard honoured
    // as above; the response with its status, headers, body and final
    // URL, or the error. Without it every such request is a network error.
    std::function<net::FetchResult(net::Url const&, net::ResourceRequest const&, net::RequestGuard const&)> fetch_resource;
    // A script of the page's own origin that fetch_resource is about to be
    // asked for — a module the graph being loaded imports — started now on
    // the host's threads, a plain GET with the page's cookies, so that the
    // request for it finds it on its way. Only ever a hint: the policy has
    // allowed the URL already, and without it every module is fetched when
    // its turn comes.
    std::function<void(net::Url const&)> prefetch_script;
    // A WebSocket the page opens, through the host's loader (its lists, its
    // cookies, its user agent) and under the guard given; null with
    // `refused` saying why when it may not go. Without it none opens.
    std::function<std::shared_ptr<net::WebSocket>(net::WebSocket::Request, net::WebSocket::Events, net::RequestGuard const&, std::string& refused)>
        open_websocket;
    // The document's Content Security Policy, which the realm asks about
    // every inline script, handler attribute and string it would compile,
    // and whose guards it hands the fetches above; null for a page with
    // none. The realm adopts the policies its <meta> elements carry into
    // it as they appear.
    net::ContentSecurityPolicy* policy = nullptr;
    // For an extension's world over a page, where the page's own policy
    // does not hold: the one over the strings its scripts compile and the
    // script elements they put into the page. Null for a world that may
    // compile and add any.
    std::shared_ptr<net::ContentSecurityPolicy> world_policy = {};
    // Whether the page's policy is over the inline scripts such a world adds
    // to the page all the same, as in Firefox.
    bool page_judges_inline_scripts = false;
    // For such a world too: the same extension's world over another document
    // of the page's, one of its frames, which a script of this one has
    // reached. Null where the host keeps no worlds of its own: the frame's
    // is then made with the frame's hooks alone.
    std::function<Realm*(Realm& frame)> world_over = {};
    // The clock timers run on, in milliseconds. Wall time by default; the
    // replay and the tests give a virtual one so a timer fires when the
    // script says, deterministically.
    std::function<double()> now;
    // The time origin of a document's realm, on the `now` clock: when its
    // navigation began (HTML §7.4.2.3, navigation params' time origin),
    // so performance.now() counts the document's own fetch as every engine
    // does. Unset, the realm's making is the origin (a frame, a test).
    std::optional<double> time_origin;
    // Whether a running script should be stopped now (the runners' deadline,
    // the shell's slow-script guard). Polled every few thousand steps.
    std::function<bool()> should_stop;
    // The ceiling on the page's script heap, in bytes (js::Heap::set_limit):
    // a page whose scripts hold more has them stopped, and its console says
    // so. 0 is none. The page's frames share its heap, and so its ceiling.
    std::size_t js_heap_limit = 0;
    // Told once, when the page's heap is found over that ceiling and its
    // scripts are stopped: the host's to tell the reader.
    std::function<void()> out_of_memory;
    // The page's own document gave itself another address without loading
    // anything — history.pushState, or replaceState when `push` is false:
    // the host's session history and its address field follow. So does it
    // when a frame goes somewhere, which is a step of the tab's too, and when
    // a frame is gone and the steps only it had made with it. `step` is where
    // the tab is now.
    std::function<void(net::Url const& url, HistoryChange change, int step)> history_changed;
    // The tab's history, kept through all of its documents; without it the
    // page has one of its own.
    std::shared_ptr<SessionHistory> session_history;
    // history.back(), forward() and go(): so many entries on, once the script is over.
    std::function<void(int delta)> traverse_history;
    // The border box of an element as laid out; nullopt for one that has no
    // box (display: none, or nothing laid out yet). The host lays the page
    // out first when the tree has changed since.
    std::function<std::optional<LayoutBox>(dom::Element const&)> layout_box;
    // The boxes of several elements of this document at once, as layout_box
    // answers each, found in one walk; an element with none is left out.
    // Optional: without it each is asked for alone.
    std::function<std::unordered_map<dom::Element const*, LayoutBox>(std::vector<dom::Element const*> const&)> layout_boxes;
    // The boxes of part of a Text node's data, UTF-16 offsets from and to,
    // as laid out (find_text_boxes): none when it is not drawn.
    std::function<std::vector<LayoutBox>(dom::Node const&, std::uint32_t, std::uint32_t)> text_boxes;
    // The element's computed style, for getComputedStyle; null when unknown.
    std::function<css::ComputedStyle const*(dom::Element const&)> computed_style;
    // The computed style of one of the element's pseudo-elements, named
    // lower case without colons ("before", "first-line", "marker"), cascaded
    // when asked (css::resolve_pseudo_style); nullopt when the element has
    // no style.
    std::function<std::optional<css::ComputedStyle>(dom::Element const&, std::string_view pseudo)> computed_pseudo_style;
    // The border box of the element's ::before ("before") or ::after
    // ("after") as laid out (find_generated_box), in CSS px; nullopt for
    // none and for an inline one.
    std::function<std::optional<LayoutBox>(dom::Element const&, std::string_view pseudo)> layout_pseudo_box;
    // The element uppermost at a point of the viewport, in CSS px from its
    // top left (elementFromPoint): what the pointer there would land on, an
    // inline <svg>'s shape included; null for none.
    std::function<dom::Element const*(float client_x, float client_y)> element_from_point;
    // The place in the document's text a caret put there goes (the text
    // node and the code unit in it), nothing where there is no text.
    std::function<std::optional<std::pair<dom::Node*, std::uint32_t>>(float client_x, float client_y)> caret_from_point;
    // Runs the callback with the page's own fonts (its @font-face rules) in
    // the process's font manager, and nothing else laying out meanwhile: what
    // a canvas measures and draws text through. Without it the text is
    // shaped with whatever fonts the process holds at the moment.
    std::function<void(std::function<void()> const&)> with_fonts;
    // location.href = …, location.assign, a link followed, a form submitted —
    // with `post` what it sends, when it posts.
    std::function<void(net::Url const&, std::shared_ptr<net::PostedForm const> const& post, NavigationManner const& how)> navigate;
    // The page moved to a fragment of its own document (location.hash, a
    // link to #something): the realm has the new URL already and fires
    // hashchange; the host records the history entry, shows the address and
    // scrolls to the fragment — it loads nothing.
    std::function<void(net::Url const&, bool in_place)> navigated_to_fragment;
    // window.scrollTo and friends, and where the document stands — the
    // document asking, since a frame's document scrolls inside its frame
    // and a frame's hooks are the page's.
    std::function<void(dom::Document const& document, int x, int y)> scroll_to;
    // The host draws nothing: each document is scrolled by its own layout
    // here, a frame's too, and to its fragment by the realm.
    bool scrolls_itself = false;
    std::function<std::pair<int, int>(dom::Document const& document)> scroll_position;
    // Element scrolling (scrollTop and the like): where an element's box stands
    // and how far its content reaches, nothing for an element with no box; and
    // a move of a box that scrolls, which the host holds within its reach.
    // CSS px.
    std::function<std::optional<ElementScroll>(dom::Element const& element)> element_scroll;
    // Whether scrolling the page moves what an element is in though that is
    // held to the viewport, because it follows an anchor: across, down.
    std::function<std::pair<bool, bool>(dom::Element const& element)> follows_page;
    std::function<void(dom::Element const& element, float x, float y)> scroll_element;
    // What a scroller of the document — an element, or null for the page —
    // has to snap to (layout/ScrollSnap.h), in CSS px, nothing for one that
    // does not scroll; and the document's scrollers that snap.
    std::function<std::optional<layout::SnapContainer>(dom::Document const& document, dom::Element const* scroller)> snap_container;
    std::function<std::vector<dom::Element const*>(dom::Document const& document)> snapping_scrollers;
    // document.cookie, read and written; without these the realm keeps its
    // own list, so a page that sets and reads a cookie sees what it set. Each
    // document has the cookies of its own URL, a frame's as a third party of
    // the page (`first_party`, null for the page's own document).
    std::function<std::string(net::Url const& document, net::Url const* first_party)> cookie_get;
    std::function<void(net::Url const& document, net::Url const* first_party, std::string_view line)> cookie_set;
    // A form control's live value and checkedness (what the reader typed or
    // toggled), and setting them; without these the attributes answer.
    std::function<std::optional<std::string>(dom::Element const&)> control_value;
    std::function<void(dom::Element const&, std::optional<std::string>)> set_control_value; // nothing: the markup's again
    // A text control's selection as the host keeps it (the user's caret and
    // what they selected, dom::forms::TextSelection), and setting it; without
    // these the realm keeps its own.
    // A file input's chosen files as the host keeps them, with a number that
    // moves each time they change (what keeps input.files the same object
    // until then), and setting them (input.value = "" lets them go).
    // show_picker opens what a control has to choose from: the desktop's
    // chooser for a file input, a select's list, a color well's colors, a
    // date's calendar — for a script's click() in a user activation and for
    // showPicker(). The answer comes later, as input and change.
    std::function<std::optional<std::pair<std::vector<dom::forms::ChosenFile>, std::uint64_t>>(dom::Element const&)> control_files;
    std::function<void(dom::Element const&, std::vector<dom::forms::ChosenFile>)> set_control_files;
    std::function<void(dom::Element&)> show_picker;
    // The reader is told what is wrong with a field that has just been given
    // the focus for it: its validation message, for as long as it has one.
    std::function<void(dom::Element const&)> report_validity;
    // The reader clicked a link, or pressed Enter on it, and the page let
    // them: its address and target, and the keys held. (A link that a script
    // clicks goes by navigate and open.)
    std::function<void(dom::Element const& link, net::Url const&, std::string const& target, bool ctrl, bool shift)> follow_link;
    // A link with a download attribute was clicked, by the reader or a
    // script: what it leads to is saved, under `name` where the attribute
    // gives one. `made_here`: the bytes and the type of a blob the page made.
    struct MadeHere {
        std::vector<std::uint8_t> bytes;
        std::string type;
    };
    std::function<void(net::Url const&, std::string const& name, std::optional<MadeHere> made_here)> download_link;
    std::function<std::optional<dom::forms::TextSelection>(dom::Element const&)> control_selection;
    std::function<void(dom::Element const&, dom::forms::TextSelection const&)> set_control_selection;
    std::function<std::optional<bool>(dom::Element const&)> control_checked;
    std::function<void(dom::Element const&, std::optional<bool>)> set_control_checked;
    // Focus: element.focus(), element.blur() (null), document.activeElement.
    std::function<void(dom::Element const*)> focus;
    std::function<dom::Element const*()> focused;
    // A frame is closing, and these documents with it: its own, the ones
    // its window showed before, and its frames' likewise. They are alive
    // during the call and freed some time after it, so the host lets go
    // here of every pointer it keeps into them. The page's host hears it
    // for a frame at any depth; `container` is the element that held the
    // frame, in a document that stays.
    std::function<void(dom::Element const& container, std::vector<dom::Document const*> const& documents)> documents_closing;
    // An image's decoded size in CSS px, for naturalWidth and naturalHeight.
    std::function<std::optional<std::pair<int, int>>(dom::Element const&)> image_size;
    // Where an image element's picture stands, for `complete`: false while
    // it is Pending. Without the hook every image counts as complete.
    std::function<ImageState(dom::Element const&)> image_state;
    // Whether the host has still to bring a picture that the document's load
    // event waits for. Once it has brought some it says so (pictures_came).
    std::function<bool()> pictures_awaited;
    // An <img>'s decoded picture as the host holds it, for a canvas that
    // draws it; a null bitmap while it has none. Without it the realm
    // fetches and decodes the picture itself when a canvas asks for it.
    std::function<HostPicture(dom::Element const&)> image_picture;
    // Whether a picture's bytes decode: an object whose resource is a picture
    // that does not shows its fallback instead (HTML §4.8.7). Without it every
    // picture counts as one that decodes.
    std::function<bool(std::vector<std::uint8_t> const&)> image_decodes;
    // console.* output and every uncaught error, by level.
    std::function<void(std::string_view level, std::string_view message)> console;
    // The localStorage area for an origin, owned by the host and outliving
    // the realm: the page reads and writes it in place and counts each
    // change, so the host can write the area out when the count moves.
    // Without it a page's localStorage lives and dies with the document.
    std::function<StorageArea*(std::string const& origin)> local_storage;
    // The sessionStorage area for an origin, kept by the host for the tab
    // (the top-level browsing context): it lasts through the tab's
    // navigations and reloads, and goes with the tab. Without it a page's
    // sessionStorage lives and dies with the document.
    std::function<StorageArea*(std::string const& origin)> session_storage;
    // The IndexedDB storage for an origin (storage/IndexedDb.h), owned by
    // the host and shared by every page and worker at that origin; it may
    // keep its databases in files under the profile. Without it the pages
    // of one agent share an in-memory storage per origin, which ends with
    // the page.
    std::function<std::shared_ptr<idb::Databases>(std::string const& origin)> indexed_db;
    // The same for the files an origin's scripts keep for themselves
    // (navigator.storage.getDirectory(), storage/FileSystem.h).
    std::function<std::shared_ptr<fs::Storage>(std::string const& origin)> file_storage;
    // An iframe's document, for a realm of its own in this page's agent: what
    // its srcdoc or src names for the document at `base` under `policy` — or,
    // when `target` is given, what that URL names, the frame navigating there
    // on its own (its Location set, a reload) whatever its attributes say — as
    // the framing rules let it through for a frame inside `ancestors` (the
    // page first, the document at `base` last); nullopt when there is nothing
    // to show. Without it a frame's document has no realm, and
    // contentDocument is null.
    std::function<std::optional<FrameDocument>(dom::Element const& iframe, net::Url const& base,
        net::ContentSecurityPolicy* policy, std::vector<FrameAncestor> const& ancestors,
        std::optional<net::Url> const& target)> frame_document;
    // The same for a form posted into the frame: `target` asked for with it.
    // Without it such a frame shows an error document.
    std::function<std::optional<FrameDocument>(dom::Element const& iframe, net::Url const& base,
        net::ContentSecurityPolicy* policy, std::vector<FrameAncestor> const& ancestors, net::Url const& target,
        net::PostedForm const& form)> posted_frame_document;
    // A frame's document turned out to be another site's, which the host's
    // window kept (FrameDocument::handed): the host has a page made for it,
    // in that site's process, to be shown in the frame's place. `link` is
    // what the frame's window and this document's reach each other by, this
    // document at its opener's side: the host gives what is said at this
    // side to its window (opener_link_says), and what comes from there to
    // the link (opener_link_takes). Until the host says that the page has
    // loaded (Realm::away_frame_loaded), the frame's load is owed.
    std::function<void(dom::Element const& container, std::uint64_t handed, std::vector<FrameAncestor> const& ancestors,
        std::shared_ptr<OpenerLink> link)> frame_went;

    // alert(), confirm() and prompt() (HTML §8.6.1), and the question put to
    // the reader when a page they have used says that leaving it would lose
    // something (beforeunload): the host asks, and comes back with the answer
    // once there is one. `text` is what prompt's field begins with, and what
    // it held in the answer. Unset, every question is as if dismissed.
    enum class DialogKind : std::uint8_t { Alert, Confirm, Prompt, Leave, Reload };
    struct DialogAnswer {
        bool accepted = false;
        std::string text;
    };
    std::function<DialogAnswer(DialogKind kind, std::string const& message, std::string const& text)> dialog;

    // window.open's new window: the host shows `url` in a window of its own,
    // told `referrer` (empty: none), and ties it to this document's
    // tab by `link` unless noopener left it null: the new window's
    // documents get it as `opener`, this tab's as one of `opened`.
    // Without it window.open answers null and says so on the console. With
    // `post`, a form posted into the new window.
    std::function<void(net::Url const& url, std::string const& referrer, std::shared_ptr<OpenerLink> link,
        std::shared_ptr<net::PostedForm const> const& post)> open_window;
    // Or it has the windows scripts open kept in the page's own agent, where
    // they and the page reach each other as frames do (Auxiliary.cpp). They
    // are drawn nowhere.
    bool hosts_windows = false;
    // What sent the reader to this top-level document: its document.referrer.
    std::string referrer;
    // This top-level document's tab was opened by a page (OpenerLink): its
    // window.opener stands for that page's tab. And the windows this tab's
    // documents opened, whose messages and closing reach this document.
    std::shared_ptr<OpenerLink> opener;
    std::vector<std::shared_ptr<OpenerLink>> opened;
    // This top-level document is shown in a frame of another page, which is
    // in another process (a frame of another site than its page's): the link
    // to the window that holds the frame, which is its `parent`, and the one
    // to the tab's own page, its `top`, where that is another (null: the
    // same). And the origins of the documents it is inside, nearest first,
    // as the host's window knows them: its location.ancestorOrigins, and
    // what the frames inside it go on from.
    std::shared_ptr<OpenerLink> embedder;
    std::shared_ptr<OpenerLink> embedder_top;
    std::vector<std::string> embedder_origins;
    // And the site of the tab it is shown in, under which its own site keeps
    // what it stores there (as a frame inside a page of another site does).
    std::string embedder_site;
    // One of the browser's own pages, in a tab that is tied to others: they
    // cannot speak to it, send it elsewhere or close it.
    bool tied_windows_kept_out = false;
    // window.close() of a window a script opened, and focus(): the host
    // closes or raises this document's tab.
    std::function<void()> close_window;
    // The window may close itself whoever opened it: an extension's popup,
    // which its own script closes when it is done.
    bool closes_itself = false;
    std::function<void()> focus_window;
    // Whether the reader has acted on the page lately in a way its events do
    // not tell (HTML §6.4.2, transient activation; what they do, the realm
    // knows by itself). Without it every ask counts as a gesture.
    std::function<bool()> user_activation;
    // They had acted on the document of the same origin this one follows.
    bool activated_before = false;
    // What the reader has said this page's site may do, by the permission's
    // name ("popups": open windows unasked; "autoplay": start sound by
    // itself): +1 allowed, -1 blocked, 0 nothing said, which leaves the
    // rule every site begins with. Unset, nothing is said of any.
    std::function<int(std::string_view permission)> site_permission;
    // The document's Permissions-Policy header, a repeated one joined with
    // commas; empty when it sent none (PermissionsPolicy.cpp).
    std::string permissions_policy;
    // The cameras and microphones a page may be let use (platform/Capture.h).
    // Unset, there are none.
    std::shared_ptr<platform::CaptureDevices> capture;
    // A page asks to use some: the host asks the reader, who may take their
    // time, and gives the answer once, on any thread. Nothing when
    // they turned the question away. What they have said before is
    // site_permission's "camera" and "microphone".
    std::function<void(CaptureAsk const&, std::function<void(std::optional<bool> allowed)> done)> ask_capture;
    // What the page is recording now, whenever that changes: the host shows
    // it for as long as it lasts.
    std::function<void(CaptureUse const&)> capture_changed;
    // The secret the names of the devices are made from for an origin: the
    // same as long as the site's data is kept, and different for every
    // origin. Unset, one that lasts as long as the page.
    std::function<std::string(std::string_view origin)> capture_salt;
    // The document is the page made around a media file a tab was opened
    // on: it plays with its sound unasked, as nothing else does before the
    // reader acts.
    bool media_document = false;
    // navigator.clipboard's write, once the reader's act has allowed it.
    // Unset, no script writes the clipboard.
    std::function<void(ClipboardItems const&)> write_clipboard;
    // document.execCommand('copy') or, when `cut`, 'cut': what the reader's
    // own key does with what is selected, the page's events first. True
    // when the clipboard was written.
    std::function<bool(bool cut)> copy_selection;
    // A page's element going full screen (true), or leaving it (false): the
    // host puts its chrome away and asks for the whole screen, or brings
    // them back. True when it did. Unset, no element goes full screen.
    std::function<bool(bool enter)> request_fullscreen;

    // Notifications. What the reader has said of this page's site:
    // "granted", "denied", or "default" — not asked yet, and may be.
    // Unset, "denied": a host that shows none asks no one.
    std::function<std::string()> notification_permission;
    // The page asks to be allowed: the host asks the reader, when and how
    // it sees fit, and gives the answer to
    // Realm::notification_permission_answered — "default" when the reader
    // turned the question away.
    std::function<void()> ask_notification_permission;
    // Shows a notification and names it (0: it cannot be shown). What
    // becomes of it comes back through Realm::notification_event.
    std::function<std::uint64_t(NotificationRequest const&)> show_notification;
    std::function<void(std::uint64_t id)> close_notification;

    // Called once for a document, before the first of its own scripts
    // runs — or, for one with none, when its parse is over: where what is
    // to run ahead of the page's scripts (an extension's, in a world of its
    // own) is run.
    std::function<void()> before_scripts;
    // Called when the document has been read and its DOMContentLoaded has
    // been heard, with its pictures and frames still to come.
    std::function<void()> content_loaded;
    // The same of each of the page's frames, however deep, and more: see
    // FramePoint. `container` is the element the frame is in, which stays
    // the same through every document the frame shows.
    std::function<void(Realm& frame, dom::Element const& container, FramePoint point)> frame_point;
    // Asked of the page's host for each document one of its frames, however
    // deep, is about to show: a frame whose document is an extension's own
    // is given that extension's hooks (`extension` and the rest, below), so
    // that it has the extension API wherever it is embedded. `origin` is the
    // origin the document will have, which is nobody's in a sandbox.
    std::function<void(HostHooks& frame_hooks, net::Url const& address, net::Url const& origin, dom::Element const& container,
        dom::Document const& document)> dress_frame;

    // A page of the browser's own that changes in place (the new-tab page):
    // what its script asks, in the words of its address's query, and the
    // answer's text. Set for such a page alone, whose scripts get it as
    // window.sashfoldPage(query); unset, as for every page of the web,
    // there is no such thing.
    std::function<std::string(std::string_view query)> own_page_request;

    // An extension's own page. Set, and answering with who the extension
    // is, its scripts get `chrome` and `browser`; unset, as for every page
    // of the web, there is no such thing. The extension's words by name
    // (nullopt: it has none of that name), and the host's answer to a
    // method of the API with its arguments as JSON.
    std::function<std::optional<ExtensionContext>()> extension;
    std::function<std::optional<std::string>(std::string_view name, std::vector<std::string> const& substitutions)> extension_message;
    // Of the page the extension's script is in: the number the extension API
    // knows a frame by, and its document's name there; the page itself by no
    // element. The number is -1 for an element with no frame.
    std::function<std::pair<std::int64_t, std::string>(dom::Element const* holder)> extension_frame;
    std::function<ExtensionAnswer(std::string_view method, std::string_view arguments_json)> extension_call;
    // Whether the extension whose page this is has been given access to the
    // site at that address (its host permissions): what its pages fetch
    // from there they read as a page of that site would, without the
    // site's leave. Unset for every other page, and for an extension's
    // scripts in a page of the web.
    std::function<bool(net::Url const&)> extension_host_access;
    // The host's loader sends a request's CORS preflight itself, once
    // whoever may refuse the request (the reader's extensions) has let it
    // go. Unset, the realm sends it before it gives the loader the request.
    bool preflights = false;

    // Web Authentication (bindings/WebAuthn.cpp). A ceremony the page's
    // navigator.credentials.create() or .get() asks for, its options already
    // validated and its client data hashed: the host finds the keys (its
    // transport), shows the reader what the ceremony asks of them (its
    // prompt), and names the ceremony (0: it cannot run one). `done` is
    // called once, on any thread, with what came of it; the realm carries
    // it to the page's thread. `site` is what the reader is shown: the RP
    // ID, never page-chosen text. Unset, no ceremony runs: the page waits
    // out its timeout and is told NotAllowedError, as with no key present.
    struct SecurityKeyAsk {
        std::string site; // the RP ID
        std::string origin; // the caller's origin, serialized
        bool cross_origin = false;
    };
    std::function<std::uint64_t(SecurityKeyAsk const& ask, auth::Request const& request, std::function<void(auth::Outcome)> done)>
        security_key_ceremony;
    // The page's AbortSignal (by_page) or its timeout, the document going
    // away (not by_page): the ceremony is cancelled, its prompt closed.
    std::function<void(std::uint64_t id, bool by_page)> cancel_security_key_ceremony;
    // Whether the document's window has the reader's focus — the tab in
    // front of the window that has the keyboard — which create() and get()
    // require of a page (Chrome and Firefox refuse an unfocused document
    // with NotAllowedError). Unset, every document has it.
    std::function<bool()> document_focused;
    // Whether the page can be seen: its tab in front, of a window that is
    // not wholly out of sight (HTML §6.2, "visibility state"). Unset, every
    // page can.
    std::function<bool()> document_visible;

    // Dedicated workers (HTML §10.2, Workers.h). With `worker_threads`, each
    // worker a document here starts runs on a thread of its own, and all it
    // asks of the network — its script, importScripts, fetch, XMLHttpRequest
    // — goes through `worker_fetch`, called ON that thread and for as long as
    // the WorkerThreads lives, whatever has become of the page: it must be
    // safe there and touch nothing of the page's. Without them a worker runs
    // on the page's own thread, a turn of its loop inside each run_pending(),
    // fetching through fetch_resource above and timed by `now`: what a test
    // or a headless run wants, since it keeps the run deterministic.
    WorkerThreads* worker_threads = nullptr;
    // Which of the host's storage partitions the page's is (a container
    // tab's name): shared workers, locks and broadcast channels are shared
    // only inside one.
    std::string storage_partition;
    std::function<net::FetchResult(net::Url const&, net::ResourceRequest const&, net::RequestGuard const&)> worker_fetch;
    // And a WebSocket a worker opens, as open_websocket opens a page's,
    // called on the worker's thread under the same terms.
    std::function<std::shared_ptr<net::WebSocket>(net::WebSocket::Request, net::WebSocket::Events, net::RequestGuard const&, std::string& refused)>
        worker_websocket;

    // A fetch on a thread of the host's loader, for a media element reading
    // a file in parts while it plays: `done` is called ON that thread with
    // what came back, and may ask for the next part from there. The agent's
    // remote tasks (and its wake loop) carry the bytes to the page's thread.
    // Unset, the element fetches its file whole on its own thread (the
    // script runner: deterministic).
    std::function<bool(net::Url const&, net::ResourceRequest const&, net::RequestGuard const&,
        std::function<void(net::FetchResult const&)> done)>
        fetch_in_background;
    // `done` above is called on the page's own thread, by a host that runs the
    // page's loop itself and needs no waking (the test runner's network).
    bool background_on_this_thread = false;

    // Where a media element's sound goes. Unset, the machine's speakers
    // (platform::AudioDevice::open); a headless run and the tests give a
    // device that hears on the page's own clock, which plays nothing.
    std::function<std::unique_ptr<platform::AudioDevice>(platform::AudioFormat const&, std::string& error)> open_audio;

    // What makes a media element's video into pictures. Unset, the machine's
    // own video hardware (media::VideoPipeline::open); a test gives a
    // pipeline over a decoder of its own, so that what becomes of the
    // pictures is tested on a machine that has no such hardware too.
    std::function<std::shared_ptr<media::VideoPipeline>(std::string const& codec_id, std::span<std::uint8_t const> codec_private, std::string& error)> open_video;

    // The host shows a video's pictures itself, from the pipeline that
    // makes them and at the moment each comes due (VideoFrame::layer), as a
    // browser's compositor does: playback is then as smooth as the display
    // however long the page's scripts keep its thread. Unset, the element
    // takes each picture at its own tick and the page paints it — what a
    // headless run wants, where the page's clock is the only clock.
    bool video_layers = false;

    // A line for each step of the event loop and the frames worth seeing — a
    // timer set or fired, a task run, a frame opened, closed or navigated, a
    // navigation asked, a message delivered — for a host that wants to know
    // why a page waits. Nothing by default.
    std::function<void(std::string_view)> trace;

    // Called before the viewport below is read, by a realm whose viewport may
    // have changed without anyone saying — a frame's, which is its container's
    // box in a layout its page owns. The realm's own; a host leaves it unset.
    std::function<void()> refresh_viewport;
    float viewport_width = 1024; // CSS px, for innerWidth and matchMedia
    float viewport_height = 768;
    // Device px per CSS px: devicePixelRatio, and the scale matchMedia's
    // context carries. Every box and position the hooks above answer with
    // is in CSS px; the host divides its device px by this before answering.
    float device_scale = 1;
    std::string user_agent; // navigator.userAgent
};

// How the host describes an event it fires into the page.
struct EventInit {
    bool bubbles = false;
    bool cancelable = false;
    bool composed = false;
};
struct MouseInit {
    int client_x = 0;
    int client_y = 0;
    int button = 0; // 0 left, 1 middle, 2 right
    int buttons = 0; // the buttons held while the event fires (UI Events §5.3.3)
    int movement_x = 0; // since the last move (Pointer Lock §4); the realm fills these in
    int movement_y = 0;
    int detail = 1; // the click count
    bool ctrl = false;
    bool shift = false;
    bool alt = false;
    bool meta = false;
    bool pointer = false; // a PointerEvent (pointerId 1, "mouse") rather than a MouseEvent
    bool trusted = true; // false for a script's own click()
    dom::Element* related_target = nullptr; // mouseover/out, enter/leave: the other element
};
// What a release gave: the click, where it fired (the nearest common
// ancestor of where the button went down and came up), and whether its
// default action — following a link, pressing a control — may proceed.
struct PointerRelease {
    dom::Element* click_target = nullptr;
    bool proceed = true;
};
struct KeyInit {
    std::string key; // "a", "Enter", "ArrowLeft"
    std::string code; // "KeyA", "Enter", "ArrowLeft"
    int key_code = 0;
    int location = 0; // KeyboardEvent's DOM_KEY_LOCATION_*: 1 left, 2 right, 3 the numeric pad
    bool ctrl = false;
    bool shift = false;
    bool alt = false;
    bool meta = false;
    bool repeat = false;
};
struct InputInit {
    std::string data;
    std::string input_type = "insertText";
};

// The counts a host reports (--report, the dashboard).
struct ScriptStats {
    int scripts_run = 0; // scripts prepared and executed, classic and module alike
    int modules_run = 0; // of those, module scripts
    int scripts_failed = 0; // of those, ended by an uncaught exception
    int scripts_skipped = 0; // a type the engine does not run (JSON, a template, an import map)
    int scripts_refused = 0; // inline scripts and handlers the page's Content Security Policy refused
    int external_fetched = 0;
    int external_failed = 0;
    int timers_fired = 0;
    int events_dispatched = 0;
    int uncaught_errors = 0; // in any callback: scripts, timers, listeners
    // Every exception raised, whether the page caught it or not, and the
    // messages of the first few kinds. A page that tries something the
    // engine cannot do and catches the failure looks silent otherwise, so
    // this is what says it happened at all.
    std::uint64_t throws = 0;
    std::map<std::string, long> throw_messages;
    double script_ms = 0; // time inside the engine, all entries together
    // Custom elements (§4.13): the names the page defined, how many
    // elements became one of them, and how many constructors threw. A page
    // built out of components that defines many and upgrades none is a page
    // that will look empty, which is what the count is here to show.
    int custom_elements_defined = 0;
    int custom_elements_upgraded = 0;
    int custom_elements_failed = 0;
};

// Every <meta http-equiv=content-security-policy> in the document's head
// enforced (HTML §4.2.5.3): the realm does this before each check it
// makes, and a host that parsed without a realm does it once after.
void adopt_meta_policies(net::ContentSecurityPolicy& policy, dom::Document const& document);

// Which navigable container an element is: an iframe; the obsolete frame
// (HTML §16.3.2), which is an iframe without srcdoc and sandbox; an object or
// an embed, which has a window only for a document its data or src names
// (§4.8.6, §4.8.7); None for any other element, and for any of these names
// outside the HTML namespace.
enum class ContainerKind { None, IFrame, Frame, Object, Embed };
ContainerKind container_kind(dom::Element const& element);
inline bool is_navigable_container(dom::Element const& element) { return container_kind(element) != ContainerKind::None; }
// A container's srcdoc attribute, which only an iframe has; null for a frame
// with one, whose srcdoc names nothing.
dom::Attr const* container_srcdoc(dom::Element const& element);

// What a frame shows, as HTML reads its container's attributes: "srcdoc:"
// and the text, or "src:" and the URL resolved against `base`; empty for
// nothing — no src, an empty one, about:blank, or one that does not parse.
// The key a frame's document is opened and drawn under.
std::string frame_source(dom::Element const& container, net::Url const& base);

struct Agent;

class Realm final : public js::RootProvider, public html::ScriptRunner {
public:
    Realm(dom::Document& document, net::Url url, HostHooks hooks);
    ~Realm() override;
    Realm(Realm const&) = delete;
    Realm& operator=(Realm const&) = delete;

    js::Interpreter& interpreter();
    // SASHFOLD_THROW_TRACE=1: every exception raised in this realm's
    // interpreter, caught or not, on stderr with the functions that were
    // running. A page that tries what the engine cannot do and catches the
    // failure leaves no other trace, so this is what says which thing it
    // tried. SASHFOLD_EVAL_TRACE=1: every string the page turns into code.
    void trace_if_asked();
    // How another thread wakes this page's loop when it hands the agent a
    // task (a media file's part, a worker's word): set by a host whose
    // pages run on threads of their own.
    void set_wake_loop(std::function<void()> wake);
    dom::Document& document();
    // The document's URL as scripts see it: history.pushState moves it.
    net::Url const& url() const;
    // The document's origin as it is written: "null" for an opaque one.
    std::string origin_text() const;
    // The referrer that this document gives an address it sends the reader
    // to, by its policy and by the link's rel and referrerpolicy, if it is a
    // link's; empty for none.
    std::string referrer_to(net::Url const& target, dom::Element const* link = nullptr) const;
    // What the document's relative URLs are resolved against (HTML §2.4.3):
    // its own URL, or the href of its base element.
    net::Url const& base_url() const;
    // The URL of the document's origin: its own, or an srcdoc document's
    // parent's.
    net::Url const& origin_url() const;
    HostHooks& hooks();

    // --- Wrappers -----------------------------------------------------------
    // The script object for a node, made on first use and cached on it.
    js::Object* wrap(dom::Node&);
    js::Value wrap_or_null(dom::Node*);
    // The node behind a value; null when it is not a node wrapper made in
    // this realm's agent.
    dom::Node* node_of(js::Value const&) const;
    // The global object, which is the window.
    js::Object* window() const;

    // --- The document's own parse -------------------------------------------
    // Parses the realm's document from a response's bytes by the parser its
    // content type asks for (XML's for an XML type, HTML's for any other),
    // this realm running the scripts unless `scripting` is off, and records
    // the type as the one the document reports. An empty type is text/html.
    void parse_document(std::string_view bytes, std::string_view content_type, bool scripting = true);

    // --- Scripts ------------------------------------------------------------
    // The parser's hook: prepares the script element (§4.12.1.1) and runs a
    // classic inline or external script now, or queues a deferred one.
    void run_script(dom::Element& script, html::TreeBuilder& builder) override;
    void run_script(dom::Element& script) override;
    // The parser's other hook: an iframe it inserted gets its initial
    // about:blank document, and that document's load, before the next token.
    void frame_inserted(dom::Element& iframe) override;
    bool shadow_root_refused(dom::Element& host) override;
    void custom_element_inserted(dom::Element& element) override;
    // And a video, audio or source element it inserted.
    void media_inserted(dom::Element& element) override;
    // Runs global code in this realm; an uncaught exception goes to the
    // console and is counted. `name` is for messages.
    js::Outcome run(std::string_view utf8_source, std::string name);
    // A line typed into the developer tools' console: run as a script of the
    // page, its value described in words. False when it threw, which the page
    // does not hear of: the words are then the error.
    std::pair<bool, std::string> run_console_line(std::string_view utf8_source);
    // Every property of a computed style as getComputedStyle writes it, by
    // name.
    std::vector<std::pair<std::string, std::string>> computed_values(dom::Element const& element, css::ComputedStyle const& style);
    // A declaration's value, or a rule's selector, written out.
    static std::string css_text(std::vector<css::ComponentValue> const& values);
    // The script world of that name over this document, made the first time
    // it is asked for with the hooks `make` gives it: where an extension's
    // scripts run in the page, apart from the page's own and from every
    // other extension's. And the one there is, or null.
    Realm& world(std::string_view name, std::function<HostHooks()> const& make);
    Realm* existing_world(std::string_view name);
    // A module worker's script, `name` its URL: why its graph could not be
    // loaded, or none (what its evaluation throws is reported as uncaught).
    std::optional<std::string> run_module(std::string_view utf8_source, std::string const& name);
    // A WebDriver-like command channel for a host that automates the page
    // (the test runner's testdriver vendor script): a function
    // `__sashfold_automation(command, node, argument)` put on the window,
    // answering with the host's string or null. The vendor script takes it
    // and deletes it before any test runs, so no test sees it. A host that
    // automates nothing never calls this.
    using AutomationCommand = std::function<std::optional<std::string>(std::string_view command, dom::Node* node, std::string_view argument)>;
    void install_automation(AutomationCommand command);
    // The parser is done: readyState moves to interactive, the deferred
    // scripts run, DOMContentLoaded fires, then load; readyState is
    // complete.
    void document_parsed();
    std::string const& ready_state() const;

    // --- Events -------------------------------------------------------------
    using EventInit = bindings::EventInit;
    using MouseInit = bindings::MouseInit;
    using KeyInit = bindings::KeyInit;
    using InputInit = bindings::InputInit;
    // Fires an event of `type` at a node — or at the window when null —
    // through the capture, target and bubble phases. False when a listener
    // called preventDefault on a cancelable event: the host then skips
    // the default action.
    bool dispatch_event(dom::Node* target, std::string_view type, EventInit init = {});
    // The reader moved the focus — a press on a control, Tab — and the
    // host has already recorded it: the events a script's focus() fires,
    // blur and focusout at the element that had it, focus and focusin at
    // the one that has it now. Either may be null, or another realm's (a
    // frame's), which is then not this realm's to tell.
    void focus_moved(dom::Element const* previous, dom::Element const* now);
    // The two halves of such a move, for a host that unfocuses the old
    // element before it focuses the new one (HTML §6.6.4): blur and
    // focusout at the element that lost the focus, relatedTarget `next`;
    // focus and focusin at the one that has it, relatedTarget `previous` —
    // either only where both are in one document. Fired in the realm of the
    // element's own document, this one's or a frame's below it.
    void blurred(dom::Element const& element, dom::Element const* next);
    void focused(dom::Element const& element, dom::Element const* previous);
    // Tab (backward: Shift+Tab) where the host has no window of its own —
    // the test runners: the focus moves to the next stop of the frame tree's
    // sequential navigation order (dom::focus), shown, with its events; past
    // the last it leaves the page, and the next Tab comes in at the first.
    void sequential_focus(bool backward);
    // The reader activated an element from the keyboard (Enter on a link or
    // a button, Space on a button, a check box, a summary): a trusted click
    // at it, detail 0, with no pointer or mouse events before it and the
    // keys' modifiers, then its activation behavior — the link followed, the
    // form submitted or reset, the details toggled — unless a listener
    // canceled it (then false). keyboard_activates says which key activates
    // what (key as KeyInit::key names it, "Enter" or " ").
    bool keyboard_click(dom::Element& element, KeyInit const& keys);
    // The focused element of the page and its frames, as the realm knows it
    // (the host's, through HostHooks::focused, where it keeps one): an
    // element of this realm's document or of a frame's; null when the
    // viewport has the focus.
    dom::Element const* focused_in_tree();
    // The reader's answer to HostHooks::ask_notification_permission:
    // "granted", "denied" or "default". Every requestPermission() waiting
    // on it is settled with it.
    void notification_permission_answered(std::string_view state);
    // What the host has for an extension's page (ext/Bus.h's events, as
    // JSON): the answer to a call, a message from another part of the
    // extension, an event of the API. Nothing where the page is no
    // extension's.
    void extension_event(std::string_view json);
    // A user script of an extension's is about to run in `user`, one of its
    // worlds over this one's document: the extension's script here that
    // prepares such worlds hears of it, with what was registered along with
    // the script, as JSON.
    void before_user_script(Realm& user, std::string_view metadata);
    // Scripts an extension sends in, run one after the other as scripts of
    // this world, and the value of the last handed to `done`: as the JSON
    // text of its plain data, or `cloned`, as the text of a structured
    // clone in base64, quoted. A promise is waited for when `wait` says so.
    // `cloned` too says that one that throws ends the row, its words given
    // to `done` as the error; else it is the page's console that hears of
    // it, and its value is null. `done` may be called later, or never: the
    // document may go first.
    struct InjectedScript {
        std::string source;
        std::string name;
    };
    void run_injected(std::vector<InjectedScript> const& scripts, bool cloned, bool wait,
        std::function<void(std::string const& result, std::string const& error)> done);
    // This realm's own waiting asks settled (the page's answer, told to a
    // frame of its origin that asked through it).
    void answer_notification_asks(std::string_view state);
    // What became of a notification HostHooks::show_notification named:
    // "show" (the desktop has it), "click", "close", or "error" (it could
    // not be shown). The event of that name fires at the Notification.
    // False when it was a `click` the page canceled: the reader's press is
    // then the page's alone, and the host brings nothing forward (§2.7
    // "activate"); true otherwise.
    bool notification_event(std::uint64_t id, std::string_view type);
    // The host's window (or what it shows the page in) has another size, in
    // CSS px: innerWidth and the media queries read it from now, and a task
    // fires resize at the window and change at each MediaQueryList whose
    // answer moved (HTML §8.1.7.3 "run the resize steps", "evaluate media
    // queries and report changes"). With `device_scale`, the device px to a
    // CSS px have changed too — the window moved to another display, the
    // reader zoomed the page — which devicePixelRatio and the resolution
    // media queries answer by from now, in this document and its frames'.
    void viewport_changed(float width, float height, float device_scale = 0);
    // What the reader prefers of every page has changed (css::
    // page_preferences: dark pages, less motion): the page's media query
    // lists are asked again, and those that changed say so.
    void preferences_changed();
    // A box the reader or a script moved — null for the page itself: it hears
    // scroll in a task, once however often it moved before the task ran
    // (CSSOM View §13.1); the page's goes to the document and bubbles to the
    // window.
    void scrolled(dom::Element const* element);
    // Brings an element into view as a link to it does: its block start at
    // the top (HTML §7.4.6.3 "scroll to the fragment").
    void show_element(dom::Element& element);
    // A form the reader submits (a submit button pressed, Enter in a field):
    // its constraints checked interactively unless it or the submitter says
    // novalidate, then a SubmitEvent the page may cancel, then the navigation
    // it asks for (HTML §4.10.21.3).
    void submit_form(dom::Element& form, dom::Element* submitter);
    // Enter in a field of a form (HTML §4.10.21.2 "implicit submission"):
    // the form's default button clicked, or, with none, the form submitted
    // when at most one of its fields blocks that. False when the field has
    // no form.
    bool implicit_submission(dom::Element& field);
    bool dispatch_mouse_event(dom::Node& target, std::string_view type, MouseInit const&);
    // The reader's wheel over an element (UI Events §5.4): a trusted wheel
    // event, its deltas in px (deltaMode 0), bubbling and cancelable. False
    // when a listener canceled it: the host then scrolls nothing.
    bool wheel(dom::Element& target, MouseInit const&, double delta_x, double delta_y);
    // Where a wheel listener that may cancel the wheel stands: its elements,
    // and whether one stands over the whole page. The window scrolls the page
    // ahead of its thread only where none does.
    std::vector<dom::Element const*> wheel_listening_elements() const;
    bool wheel_listening_everywhere() const;
    // The pointer over the page (UI Events §5.3, Pointer Events §5.2): the
    // host says which element is under it now, or none, and where; the
    // realm fires what moved — pointerout and pointerleave up the chain the
    // pointer left, pointerover and pointerenter down the chain it entered,
    // the mouse counterparts of each after them, then pointermove and
    // mousemove — and keeps the element for next time.
    // `moved` false: the pointer stood still and the page changed under it
    // — the boundary events fire, the move events do not.
    dom::Element* document_root() const; // null for a document with no element
    // The element a script gave the pointer to (Pointer Events §10) takes it,
    // and the one that had it is told, before the next event of the pointer.
    void settle_pointer_capture(MouseInit const&);
    void pointer_moved(dom::Element* target, MouseInit const&, bool moved = true);
    // A button pressed over an element: pointerdown, then mousedown unless
    // the pointerdown was canceled. False when the mousedown was canceled:
    // the host then skips what a press does on its own (focus, selection).
    bool pointer_pressed(dom::Element& target, MouseInit const&);
    // A press that became a drag (HTML §6.11.5, Pointer Events §4.2.6):
    // pointercancel where it went down, and no mouseup or click to come.
    void pointer_cancelled(MouseInit const&);
    // The button released over an element, or over nothing: pointerup and
    // mouseup there (at the pressed element when over nothing), then the
    // click at the nearest common ancestor of the pressed and the released
    // element — auxclick for a button other than the first; dblclick after
    // a second click within half a second and a few pixels.
    // `activate`: the click's activation behavior runs here too, as a
    // script's click() has it — for a host with no window to act on the
    // click itself (the test runners).
    PointerRelease pointer_released(dom::Element* target, MouseInit const&, bool activate = false);
    bool dispatch_key_event(dom::Node* target, std::string_view type, KeyInit const&);
    // The reader asked to close what is over the page (Escape, HTML §6.12 and
    // the close watchers): the popover or dialog opened last, of those Escape
    // closes, goes, a dialog after a cancel event the page may stop. True
    // when there was one, whatever the page made of it.
    bool close_requested();
    bool dispatch_input_event(dom::Node& target, std::string_view type, InputInit const& init = {});
    // The reader changed a text control's selection (the window's caret
    // keys, a drag, a double click): selectionchange at the control, and
    // select when text is selected now (HTML §4.10.18.6, "when the user
    // changes the element's selection").
    void text_control_selection_changed(dom::Element& control, bool selected);
    // A reader's edits of a text control where the host keeps no control
    // state of its own (the test runners; the window has its fields'): a
    // text, search, tel, url, email, password or number input, or a textarea.
    // text_control() is its value and selection in code points, nothing for
    // another element. edit_text_control() is one edit (Input Events §4):
    // beforeinput at the control, which the page may cancel; [start, end) of
    // the value replaced by `with`, an insertion cut to the maxlength, the
    // caret after it; then input. False when the value did not change.
    // select_in_text_control() moves its caret or selection as a key or a
    // drag does. commit_text_control() fires the change owed since the
    // reader's first edit (HTML §4.10.5.5): at Enter, and when the control
    // loses the focus, which the realm does itself.
    struct TextControl {
        std::u32string text;
        dom::forms::TextSelection selection;
    };
    std::optional<TextControl> text_control(dom::Element const& control);
    bool edit_text_control(dom::Element& control, std::string_view input_type, std::size_t start, std::size_t end, std::u32string with);
    void select_in_text_control(dom::Element& control, dom::forms::TextSelection const& selection);
    void commit_text_control();
    // The reader stepped a number input (an arrow key, its spin button):
    // beforeinput, the value moved by `steps` of its step as stepUp() moves
    // it, input and change. False when nothing moved.
    bool step_number_control(dom::Element& control, int steps);
    // The document's selection (Selection.cpp): its anchor and focus, none
    // when it has no range; set by the window between two points (each in
    // this document, an offset past a node's length clamped); taken away.
    // Every change queues a selectionchange; the version moves with each.
    struct SelectionPoints {
        dom::Node* anchor = nullptr;
        std::uint32_t anchor_offset = 0;
        dom::Node* focus = nullptr;
        std::uint32_t focus_offset = 0;
    };
    std::optional<SelectionPoints> selection() const;
    void set_selection(dom::Node& anchor, std::uint32_t anchor_offset, dom::Node& focus, std::uint32_t focus_offset);
    void clear_selection();
    // The caret moved by a character or a word as an arrow key moves it
    // (Shift: the selection's focus alone), not past `within` when given —
    // the editing host. False when there was nowhere to go.
    bool move_selection(bool extend, bool forward, bool word, dom::Node const* within = nullptr);
    std::uint64_t selection_version() const;
    // A reader's edit of rich text (Editing.cpp), named by its inputType
    // ("insertText", "deleteContentBackward", "insertParagraph", ...):
    // beforeinput at the editing host the selection is in, which may cancel
    // it, the change, then input. False when the selection is in no editing
    // host, and the window should do what the key does elsewhere.
    bool edit(std::string_view input_type, std::string const& data = {});

    // The clipboard events (Clipboard API §5): `copy`, `cut` or `paste`
    // fired at the focused editable element, else at the element the
    // selection starts in, else at the body, with a clipboardData the page
    // reads (paste) or fills (copy, cut). Cancelled: the page took the
    // action as its own, and `items` is what it set (a copy or cut whose
    // listener set nothing leaves the clipboard as it was).
    using ClipboardItems = bindings::ClipboardItems;
    struct ClipboardOutcome {
        bool cancelled = false;
        std::optional<ClipboardItems> items;
    };
    ClipboardOutcome clipboard_event(std::string_view type, ClipboardItems const* pasted = nullptr);
    // The document's selection as markup for the clipboard's text/html
    // (empty when nothing is selected).
    std::string selection_markup();
    // The same as text: what the selection's range holds.
    std::string selection_text();
    // A paste into the editing host the selection is in: the markup when
    // there is some and the host takes it, else the text, as
    // insertFromPaste with the data on beforeinput's dataTransfer.
    bool paste_into_editing_host(ClipboardItems const& items);

    // An input method's composition in the editing host the selection is in
    // (UI Events §5.7, Input Events): compose() starts one (compositionstart)
    // or updates it — compositionupdate, then beforeinput and input of
    // insertCompositionText with the composing text put in the DOM where
    // the selection was, as Chrome does. end_composition() ends it with the
    // text committed (nullopt: what is composed stays) and compositionend.
    // False when there is no editing host, or no composition to end.
    bool compose(std::string const& text);
    bool end_composition(std::optional<std::string> const& committed);
    bool composing() const;
    // Where the composing text is, to be underlined: its text node and the
    // code units it spans there.
    struct CompositionSpan {
        dom::Node* node = nullptr;
        std::uint32_t start = 0;
        std::uint32_t end = 0;
    };
    std::optional<CompositionSpan> composition_span() const;

    // Drag and drop (HTML §6.11.5), the page's side of it. drag_start()
    // fires dragstart at the source with the store holding `data` (the
    // page may change it, or cancel: false, and there is no drag);
    // `kind` is "selection", "link" or "element". drag_event() fires drag,
    // dragenter, dragover, dragleave, drop or dragend at a node with the
    // store in the mode that event gives it and dropEffect as the standard
    // sets it first; true when not cancelled. The drag's operation as the
    // page left it (dropEffect after dragenter/dragover), its data, and an
    // end that lets the store go.
    bool drag_start(dom::Element& source, MouseInit const&, std::vector<std::pair<std::string, std::string>> data, std::string kind);
    bool drag_event(dom::Node& target, std::string_view type, MouseInit const&, std::string const& operation = "none");
    // A drag from another program over the page (HTML §6.11.5 with no source
    // here: no dragstart, drag or dragend): a store with the formats it
    // offers, their data empty until the drop, and the files it carries —
    // seen as "Files" in types while it moves, as Files in drop.
    void external_drag_start(std::vector<std::string> const& formats, std::vector<dom::forms::ChosenFile> files);
    // The drag's data, read from the program at the drop, put in the store
    // before the drop is fired.
    void external_drag_data(std::vector<std::pair<std::string, std::string>> data);
    bool dragging() const;
    std::string drag_drop_effect() const;
    std::string drag_effect_allowed() const;
    std::vector<std::pair<std::string, std::string>> drag_data() const;
    dom::Element* drag_source() const;
    std::string drag_kind() const;
    void drag_finished();
    // A drop into the editing host the selection is in (put at the drop
    // point first): insertFromDrop with the data on beforeinput's
    // dataTransfer, the dragged selection deleted first (deleteByDrag) when
    // it moves within the document. False when there was no editing host.
    bool drop_into_editing_host(std::vector<std::pair<std::string, std::string>> const& data, bool move_from_selection,
        std::optional<SelectionPoints> const& dragged);
    // The editing host around a node: its outermost contenteditable element,
    // the body in designMode; null when the node is not editable.
    dom::Element* editing_host(dom::Node& node);
    // The host navigates this window to `target` as the document would
    // navigate itself — a click on one of its links, one of its forms
    // submitted: a page hands it to its host, a frame schedules it on the
    // frame. False when the document's sandbox forbids it.
    bool navigate(net::Url const& target);
    // The name a link's target names this window by: its navigable's, or
    // nothing once it has none.
    std::optional<std::string> target_name() const;
    // The document's load event is over: a script that sends the page on
    // before that leaves no entry behind (HTML §7.2.4, Location-object navigate).
    bool completely_loaded() const;

    // --- Page visibility ----------------------------------------------------
    // Asks the host whether the page can be seen (HostHooks::
    // document_visible) and, when that has changed since the last look,
    // tells its document and then its frames' (HTML §6.2,
    // visibilitychange). True when any was told.
    bool look_at_visibility();

    // --- Frames that are pages of their own ----------------------------------
    // The page that shows a frame's document elsewhere (HostHooks::
    // frame_went) has loaded it: the frame's load event, and this
    // document's own when that was all it waited for. `container` is an
    // element of this realm's document, or of one of its frames'.
    void away_frame_loaded(dom::Element& container);
    // Whether a frame of this realm's document shows a page of its own from
    // elsewhere: there is nothing of its document here to draw.
    bool frame_is_away(dom::Element const& container) const;

    // --- Capturing ----------------------------------------------------------
    // What the reader has said of a permission has changed (site_permission
    // answers differently now): each PermissionStatus of the page and its
    // frames says so, and what was allowed and is no longer ends.
    void permissions_changed();
    // A camera or a microphone was plugged in or taken away.
    void capture_devices_changed();
    // Ends everything the page records, as the reader may ask at any time.
    void stop_capture();

    // --- Leaving the page ---------------------------------------------------
    // Whether leaving would have the reader asked: a window of the page's
    // has a beforeunload listener and has been used (HTML §7.4.2.3).
    bool guards_leaving() const;
    // The reader did something to the page that no key or press of theirs on
    // it tells: chose from a list the host drew (HTML §6.4.1). And whether
    // they ever did anything.
    void reader_acted();
    bool has_been_active() const;
    // Fires beforeunload at the page's windows, the page's own first; where
    // one says something would be lost, asks the reader. False when they
    // stay.
    bool may_leave(bool reload);
    // Takes the page and its frames to a step of the tab's history that the
    // page's own document was shown at: false, and nothing done, for any other.
    bool go_to_step(int step);
    // The page's documents are told they go: pagehide, visibilitychange,
    // unload (HTML §7.5.9). For the host, before it ends the realm. Told
    // once; nothing a listener does then opens or navigates anything.
    // The Refresh header the document came with, followed once it has loaded.
    void refresh_after_load(std::string_view header);
    void unload();

    // --- The event loop -----------------------------------------------------
    // Runs every timer due by now on the hooks' clock, oldest first, and the
    // microtasks each leaves behind. A timer set while running waits for
    // the next call, so a host can paint between. True when anything ran.
    bool run_pending();
    // When the earliest pending timer is due, on the hooks' clock.
    std::optional<double> next_timer_due() const;
    bool has_pending_timers() const;
    // Runs the pending microtasks now (the checkpoint every entry from the
    // host performs on its way out).
    void perform_microtask_checkpoint();

    // Every change a script made to the tree, an attribute or a style: the
    // host re-styles and re-lays out when this moves.
    std::uint64_t mutation_count() const;
    // This document's count with those of its frames that have realms here,
    // at any depth: what a host that draws the frames watches.
    std::uint64_t tree_mutation_count() const;
    // Of this document's own count, the changes that reach its boxes only
    // through its styles: its animations' and transitions' steps, and the
    // attributes layout does not read itself. When tree_mutation_count
    // moves by just as much, no node or text changed, no attribute layout
    // reads, and nothing in a frame.
    std::uint64_t style_mutation_count() const;
    void note_mutation();

    // The pictures this document's video elements show now (not its
    // frames'): what a host draws them with, and watches to repaint.
    std::vector<VideoFrame> video_frames();
    // A media element of this document as its controls show it; nothing
    // for any other element.
    std::optional<MediaStatus> media_status(dom::Element const& element);
    void media_action(dom::Element const& element, MediaAction action, double value = 0);
    // The host has the resource an element of this document names now — an
    // <img>'s picture, a <link rel=stylesheet>'s sheet — or knows it cannot
    // be had or read: the element's load or error event, fired in a task of
    // the event loop as HTML §4.8.4.3.4 and §4.6.7 queue it — never while
    // the script that set the source is still running. The host tells each
    // source it takes once.
    void resource_settled(dom::Element const& element, bool available);
    // The host has brought pictures, or given up on them: the load event goes
    // out, in a task after theirs, if it waited for nothing else.
    void pictures_came();
    // The document is parsed and its load event has not gone out.
    bool load_waits() const;
    // For a host on a virtual clock, which moves faster than pictures are
    // made: waits, up to `timeout_ms` of real time, until every video shows
    // the frame due at its position. How many do.
    std::size_t settle_video(double timeout_ms);
    // The reader left full screen (Esc): the page's element is let go and
    // told, as by exitFullscreen().
    void exit_fullscreen();

    ScriptStats const& stats() const;

    void trace_roots(js::Tracer&) override;
    void clear_weak_roots() override;
    std::size_t bytes_held() override;

    struct Internals;
    Internals& internals() { return *m_internals; }

    // A frame's realm, in the agent of the page it is in: made by the realm of
    // the document its iframe is in, as that realm processes the iframe.
    Realm(Internals& parent, dom::Element& container, dom::Document& document, net::Url url, HostHooks hooks);
    // The realm of an iframe's document here, when it has one.
    Realm* frame_realm(dom::Element const& iframe);
    // The agent's stand-in for its ended realms: an empty document, no hooks.
    // A script world over this realm's document (see Internals::world_of).
    struct World { };
    Realm(World, Internals& main, std::string name, HostHooks hooks);

    struct StandIn { };
    Realm(StandIn, Agent& agent, dom::Document& document);
    // A dedicated worker's realm (Workers.cpp): an agent of its own over a
    // document nothing shows, whose global object is a
    // DedicatedWorkerGlobalScope where a page's is its window. `url` is the
    // worker script's, which the scope's location shows and its relative URLs
    // are resolved against; `origin` is the origin it runs with, its owner's.
    struct WorkerScope {
        WorkerRuntime* runtime = nullptr;
        std::string name;
        net::Url origin;
        std::string agent_cluster; // its owner's, or one of its own
    };
    Realm(WorkerScope scope, dom::Document& document, net::Url url, HostHooks hooks);

private:
    std::unique_ptr<Internals> m_internals;
};

// Whether a key activates an element (Realm::keyboard_click): "Enter" a link
// or a button, " " a button, a check box or a radio button, either a details'
// summary; not a disabled control.
bool keyboard_activates(dom::Element const& element, std::string_view key);
// The control a label is for; null when there is none.
dom::Element* labeled_control(dom::Element& label);
// That of the label an element is or is in; null outside one.
dom::Element* control_of_label_at(dom::Element* element);

// This process's: the number the window gave it, and how a deed gets to the
// window, from any thread. And one that came from there.
void set_ports_away(std::uint64_t process, std::function<void(PortDeed)> says);
void port_deed_came(PortDeed deed);

// A new link for window.open's host, and the opened window's tab gone.
std::shared_ptr<OpenerLink> make_opener_link();
// One between a frame's window and the window that holds the frame (the
// opener's side), for the page that is in the frame.
std::shared_ptr<OpenerLink> make_frame_link();
void opened_window_closed(OpenerLink&);
void opener_window_closed(OpenerLink&);
// One whose windows are both in another process, where the link itself is: what
// goes by this name there. It is told of a window that closed (`opened`: the
// one that was opened).
std::shared_ptr<OpenerLink> make_opener_link_elsewhere(OpenerLinkName name, std::function<void(bool opened)> closes);
OpenerLinkName opener_link_name(OpenerLink const& link);

// --- A link whose two windows are in two processes ---
std::shared_ptr<OpenerLink> make_opener_link_as(OpenerLinkState const& state);
// A page of this process is at that side: what it does to the other side, when
// that is away, is said by `says`, on the page's thread.
void opener_link_says(OpenerLink& link, bool opened, std::function<void(WindowDeed)> says);
// Whether the page at that side is in another process.
void opener_link_side_is(OpenerLink& link, bool opened, bool away);
void opener_link_named(OpenerLink& link, OpenerLinkName name);
void opener_link_gone(OpenerLink const& link, bool& opened, bool& opener); // which of its windows have closed
// The two are cut apart, or the opened window has let go of its opener, as the
// other side said.
void opener_link_cut(OpenerLink& link, bool severed, bool disowned);
// Who hears that one of a link's windows is gone (true: the opened one, or
// the frame of a link between a frame and the window that holds it).
void opener_link_closes(OpenerLink& link, std::function<void(bool opened)> closes);
// A message from the other side, for the document that is at this one.
void opener_link_takes(std::shared_ptr<OpenerLink> const& link, WindowDeed deed);

}
