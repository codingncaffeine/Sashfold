// The browser's shell from the inside: Browser::Impl, which holds the window,
// its tabs and all that is drawn about them. Its functions are written in the
// Browser*.cpp files beside this one, a file to a subject; only they include it.
#pragma once

#include "ui/Browser.h"

#include "gpu/raster/DrawnPicture.h"
#include "ui/ChromeText.h"
#include "ui/BuiltinChooser.h"
#include "ui/ControlPickers.h"
#include "ui/FieldEdit.h"
#include "ui/SpellService.h"
#include "ui/Forms.h"
#include "ui/Frames.h"

#include "html/PreloadScanner.h"
#include "html/Serializer.h"

#include "bindings/BlobUrls.h"
#include "bindings/LayoutOracle.h"
#include "bindings/Realm.h"
#include "bindings/SessionHistory.h"
#include "bindings/Workers.h"
#include "core/AnimatedImage.h"
#include "core/Base64.h"
#include "core/TraceClock.h"
#include "core/Ascii.h"
#include "core/Json.h"
#include "core/Unicode.h"
#include "css/Animation.h"
#include "css/StyleResolver.h"
#include "dom/Direction.h"
#include "dom/Dom.h"
#include "dom/Focus.h"
#include "html/DocumentBase.h"
#include "html/TreeBuilder.h"
#include "js/Interpreter.h"
#include "js/ScriptPreparer.h"
#include "layout/Layout.h"
#include "layout/RunGlyphs.h"
#include "media/FrameDecoder.h"
#include "net/Cookies.h"
#include "net/FetchPool.h"
#include "net/Http.h"
#include "net/RequestOwner.h"
#include "paint/Painter.h"
#include "platform/Appearance.h"
#include "platform/Capture.h"
#include "platform/CaretBlink.h"
#include "platform/Clipboard.h"
#include "platform/MemoryWatch.h"
#include "platform/Random.h"
#include "platform/Tls.h"
#include "platform/ScriptThread.h"
#include "storage/FileSystem.h"
#include "storage/IndexedDb.h"
#include "text/Face.h"
#include "text/FontManager.h"
#include "crypto/Ec.h"
#include "crypto/Sha2.h"
#include "net/tls/X509.h"
#include "text/SashfoldMono.h"
#include "ui/PageCompositor.h"
#include "ui/PageDrawn.h"
#include "ui/PageImages.h"
#include "ui/PageAsks.h"
#include "ui/PageAway.h"
#include "ui/PageBeginning.h"
#include "ui/CaptureDoor.h"
#include "ui/DatabasesDoor.h"
#include "ui/ChosenFiles.h"
#include "ui/FilesDoor.h"
#include "ui/LoaderDoor.h"
#include "ui/PageNews.h"
#include "ui/ProfileDoor.h"
#include "ui/PdfViewer.h"
#include "ui/Cosmetic.h"
#include "ui/BookmarkSources.h"
#include "ui/Bookmarks.h"
#include "ui/BookmarksPage.h"
#include "ui/Downloads.h"
#include "platform/OpenFile.h"
#include "ext/Api.h"
#include "ext/Resources.h"
#include "ext/Store.h"
#include "ext/Stores.h"
#include "ui/AddonsPage.h"
#include "ui/DownloadList.h"
#include "ui/DownloadManager.h"
#include "ui/DownloadsPage.h"
#include "ui/DownloadBarsPage.h"
#include "ui/DownloadsPanel.h"
#include "ui/History.h"
#include "ui/HistoryPage.h"
#include "ui/Icons.h"
#include "ui/Search.h"
#include "ui/Settings.h"
#include "ui/SettingsPage.h"
#include "ui/SitePage.h"
#include "ui/SiteRules.h"
#include "ui/InternalPages.h"
#include "ui/NewTabPage.h"
#include "ui/NewTabStore.h"
#include "ui/Weather.h"
#include "ui/KeySettings.h"
#include "ui/DialogSheet.h"
#include "ui/FieldMessage.h"
#include "ui/KeySheet.h"
#include "ui/PageAccessibility.h"
#include "ui/PageSaid.h"
#include "ui/ProxyScript.h"
#include "ui/Reader.h"
#include "ui/SecurityKeys.h"
#include "ui/SourceSet.h"
#include "ui/ThemeGallery.h"
#include "ui/ThemeImport.h"
#include "ui/UpdateCheck.h"
#include "ui/WorldClocks.h"

#include <iostream>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <future>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstring>
#include <array>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <source_location>
#include <mutex>
#include <numbers>
#include <ranges>
#include <set>
#include <iomanip>
#include <sstream>
#include <memory>
#include <thread>
#include <unordered_set>
#include <utility>

namespace sashfold::ui {

namespace line {
class Line; // ui/PageLine.h
struct Lies; // ui/PageLineWords.h
struct Rows;
}

using platform::Cursor;
using platform::Key;
using platform::KeyEvent;

namespace shell_parts {

// The glyphs that are words' company — the buttons' pictures are icons
// (ui/Icons.h), not letters.
constexpr char32_t glyph_ellipsis = 0x2026;
constexpr char32_t glyph_submenu = 0x203A; // an item that opens a menu of its own
constexpr char32_t glyph_check = 0x2713;

constexpr float font_ascent_ratio = 25.0f / 32.0f;
constexpr float font_descent_ratio = 7.0f / 32.0f;

// The most a page's icon may weigh: an icon is a few kilobytes, and a
// server answering the icon's URL with a page is not one to decode.
constexpr std::size_t max_icon_bytes = 1024u * 1024u;

// The most one of a theme's pictures may weigh as a file and hold once
// decoded: a header is a few thousand pixels wide and a couple of hundred
// tall, and a wallpaper four times a 4K screen is not a header.
constexpr std::uintmax_t max_theme_picture_bytes = 16u * 1024u * 1024u;
constexpr std::int64_t max_theme_picture_pixels = 16 * 1024 * 1024;
// The largest a repeating picture may be, at the display's scale, and still
// be kept as a scaled copy to tile from; past it, it is drawn copy by copy.
constexpr std::int64_t max_theme_tile_pixels = 1024 * 1024;

// The chrome's words — a tab's title, an address, a menu — are set in a face
// of the machine's: the families the theme names, else the machine's own
// interface face and its sans-serif, through our own font stack, kerned as
// the face's tables say. The list ends at the built-in face, which is all
// there is where the machine's fonts are off, as they are for a script:
// there every measure and every pixel is what it was when that face was all
// the chrome had. The fonts a page brings along take no part: the window's
// words are never a page's to dress.
std::vector<std::string>& chrome_font_families();

// (A page's engine draws its own menus and the words at its foot in the
// chrome's face, on a thread of its own: the list is read and set under this.)
std::mutex& chrome_font_mutex();

// A list of families as CSS writes one: split at its commas, the space and
// the quotes about each taken off.
void set_chrome_font_family(std::string_view list);

text::FontStack const& chrome_fonts(bool bold = false);

// The width of a string of the chrome's. The chrome is laid out far more
// often than its words change — every check of whether a page is fresh lays
// it out, and a page with observers checks once for each element observed —
// so the widths last measured are remembered, per thread, by the face, the
// size and the text, and the same words are shaped once.
float text_width(std::u32string_view text, float size);

// The advance of the first `count` code points of a string of the chrome's:
// where a caret stands, where an underline begins.
float text_width_to(std::u32string_view text, std::size_t count, float size);

// The ascent and descent of a page run's face at its size.
text::FaceMetrics run_metrics(layout::TextRun const& run);

// The advance of the first `count` code points of a page run.
float prefix_width(layout::TextRun const& run, std::size_t count);

// A string of the chrome's, shaped as text_width measures it (a paragraph
// of its own, text/ShapedText.h): each glyph in the face that has it, at
// its pen and offset, a weight the face was not made in drawn heavier.
void draw_text(Bitmap& target, std::u32string_view text, float x, float baseline, float size,
    Color color, bool bold = false);

// The baseline that centers the chrome's face — its ascent and its descent
// at the size — in a rect.
float centered_baseline(Rect const& rect, float size);

// The string, or as much of its beginning as fits the width with an
// ellipsis after it: by what the words measure, not by their count.
std::u32string ellipsize(std::u32string text, float max_width, float size);

std::string collapse_whitespace(std::string_view text);

std::string find_title(dom::Node const& node);

// The href of the page's icon: the last <link> whose rel tokens include
// "icon" and that has an href (§4.6.6.1 makes the last of the equally
// appropriate ones the one to use); empty when the page names none.
std::string find_icon_href(dom::Node const& node);

dom::Element const* find_anchor_target(dom::Node const& node, std::string_view id);

bool starts_with_ci(std::string_view text, std::string_view prefix);

bool is_web_scheme(std::string const& scheme);

bool is_navigable_scheme(std::string const& scheme);

// strict-origin-when-cross-origin, the default: the full URL to the same
// origin, the origin alone across origins, nothing on an https-to-http
// downgrade, and nothing from pages that are not web origins.
// Who sends a tab somewhere: a page, by its address — and whether its
// origin is no one's — or an extension, by its own. Nobody, for the
// reader: an address typed, a bookmark, a page of the browser's.
struct SentBy {
    std::string address;
    bool opaque = false;
    // The referrer it gives (Referrer Policy); none said: by the default one.
    std::optional<std::string> referrer = std::nullopt;
};

std::string referrer_for(net::Url const* from, net::Url const& to);

std::size_t previous_code_point(std::string const& text, std::size_t at);

std::size_t next_code_point(std::string const& text, std::size_t at);

bool same_url(std::optional<net::Url> const& a, std::optional<net::Url> const& b);

std::string host_of(net::Url const& url);

bool is_about_blank(net::Url const& url);

bool is_about_newtab(net::Url const& url);

Color mix(Color a, Color b, float amount);

WallTime local_now();

// A moment, in seconds since the epoch, on the reader's own calendar and clock.
WallTime local_of(std::int64_t moment);

std::string trim(std::string const& text);

std::string_view bytes_view(std::vector<std::uint8_t> const& bytes);

} // namespace shell_parts

using namespace shell_parts;

// A load whose document another site's page was led to: what of it goes
// with the tab to the page that shows it (news::Load::handed).
struct HandedLoad {
    std::uint64_t number = 0;
    bool over_http = false;
    bool form_sent = false;
    bool by_script = false;
};

struct Browser::Impl {
    // A place in the page's text: a run in tree order and a code point
    // offset within it.
    struct TextPosition {
        std::size_t run = 0;
        std::size_t offset = 0;

        friend bool operator==(TextPosition const&, TextPosition const&) = default;
        friend bool operator<(TextPosition const& a, TextPosition const& b)
        {
            return a.run != b.run ? a.run < b.run : a.offset < b.offset;
        }
    };

    // The anchor stays where the selection began; the focus follows the
    // mouse or the keyboard. Equal positions are a caret with nothing selected.
    struct Selection {
        TextPosition anchor;
        TextPosition focus;
    };

    // One occurrence of the find bar's query in the page's text.
    struct Match {
        TextPosition start;
        TextPosition end;
    };

    enum class Mode { Push, Replace, Reload };

    struct Pending {
        std::size_t tab = 0;
        net::Url url;
        Mode mode = Mode::Push;
        bool https_first = false;
        // Asked for while the tab showed the internal page the address is
        // one of (queue): only then is what such an address asks to be
        // DONE honoured.
        bool own_page = false;
        // A form that posts: what goes with the navigation.
        std::optional<PostedForm> post = std::nullopt;
        // The reader wrote the address out: history counts that for more.
        bool typed = false;
        // An address written as plain HTTP that is asked for over HTTPS
        // because the reader's settings ask for HTTPS everywhere: a failure
        // is then a warning with the way on, and never a quiet step down.
        bool https_only = false;
        SentBy by = {};
        HandedLoad handed = {};
    };

    // A load begun on another thread and not yet shown (perform,
    // advance_navigations): first its document is awaited, then — the entry
    // made of it kept here — the stylesheets and scripts its markup names.
    // What a scan of a document still arriving found, and where the document
    // is from and what its headers allow.
    struct ArrivingScan {
        html::PreloadScan scan;
        net::Url url;
        std::vector<std::string> policies;
    };

    struct Navigating {
        Pending load;
        std::string referrer;
        std::shared_ptr<net::FetchTicket> document;
        double started = 0; // on the script clock, for the time origin
        bool fell_back_to_http = false; // what is awaited is the plain-HTTP retry
        std::string first_error; // what the HTTPS try said, should the retry fail too
        std::uint64_t first_handed = 0;
        std::optional<HistoryEntry> entry;
        bool fell_back = false;
        std::vector<std::shared_ptr<net::FetchTicket>> blocking;
        std::chrono::steady_clock::time_point waiting_since;
        // The document's body as it arrives, and the scan of it that may be
        // under way (scan_arriving): how much had come when the last began.
        std::shared_ptr<net::BodyTap> tap;
        std::future<std::optional<ArrivingScan>> scanning;
        std::size_t scanned_bytes = 0;
        // Set, by the thread that fetches the document, to the download it
        // turned out to be (ui/DownloadManager.h): the file is the
        // manager's from then on, and the tab stays on the page it shows.
        std::shared_ptr<loading::TakenFile> taken;
    };

    // Where a picture's bytes came from: the URL its redirects ended at and
    // what its response said of reading it from another origin.
    struct PictureOrigin {
        net::Url from;
        std::string allow_origin;
        bool allow_credentials = false;
    };
    using PictureOrigins = std::unordered_map<std::string, PictureOrigin>;

    static void note_picture_origin(PictureOrigins& origins, net::Url const& requested, net::FetchResponse const& response);

    struct Engine;

    // What stands for a page on the extensions' bus (ext/Bus.h): it leaves
    // when the last of what holds it — the page's realm, its tab — lets go.
    struct ExtensionMember {
        std::shared_ptr<ext::Store> store;
        std::uint64_t id = 0;
        std::shared_ptr<PageAway> away; // in a process of pages: the window, which has it on its bus too
        ExtensionMember(std::shared_ptr<ext::Store> the_store, std::uint64_t the_id, std::shared_ptr<PageAway> the_window)
            : store(std::move(the_store))
            , id(the_id)
            , away(std::move(the_window))
        {
        }
        ExtensionMember(ExtensionMember const&) = delete;
        ExtensionMember& operator=(ExtensionMember const&) = delete;
        void leave_window();
        ~ExtensionMember()
        {
            leave_window();
            store->native_ports().left(id);
            store->bus().leave(id);
        }
    };

    // What an extension waits for from a page: said once, and if the page
    // goes before it could be, that is said when the last of it goes.
    struct PageAnswer {
        std::shared_ptr<ext::Store> store;
        std::uint64_t to = 0; // the context that asked, and
        std::uint64_t reply = 0; // the reply it waits for
        std::shared_ptr<PageAway> away; // in a process of pages: the window, which the reply goes to
        std::string gone = "The tab was closed.";
        bool said = false;
        PageAnswer() = default;
        PageAnswer(PageAnswer const&) = delete;
        PageAnswer& operator=(PageAnswer const&) = delete;
        ~PageAnswer() { fail(gone); }
        void say(bool failed, std::string const& is)
        {
            if (!std::exchange(said, true) && store && reply != 0)
                reply_to_extension(*store, away.get(), to, reply, failed, is);
        }
        void result(std::string const& json) { say(false, json); }
        void fail(std::string const& words) { say(true, words); }
    };
    // `is`: the result as JSON, or what went wrong in words.
    static ext::ApiAnswer call_as(ExtensionMember const& member, std::string_view method, std::string_view arguments);
    static void reply_to_extension(ext::Store& store, PageAway* away, std::uint64_t to, std::uint64_t reply, bool failed, std::string const& is);

    // What an extension sends into a page: scripts to be run there, or
    // style sheets to be put on or taken off.
    struct Injection {
        std::string extension;
        std::vector<bindings::Realm::InjectedScript> scripts;
        std::vector<dom::Document::HostSheet> sheets;
        bool sheets_off = false;
        bool main_world = false;
        std::optional<std::string> user_world; // one of the worlds for user scripts
        bool tabs_api = false; // tabs.executeScript and its like, with their answers
        bool match_blank = false; // of those: documents with no address of their own too
        bool all_frames = false;
        bool at_start = false; // not held until the document is read
        std::vector<std::int64_t> frames; // none: the page's own document
        std::vector<std::string> documents;
        std::uint64_t tab = 0; // as extensions number it
        std::string pressed_for; // the site the reader's press lets the extension onto
        std::shared_ptr<PageAnswer> answer;
    };
    // What a page asks the reader for before it may record, and what is to
    // be told of the answer.
    struct CaptureQuestion {
        std::string site; // its origin
        bindings::CaptureAsk ask;
        std::function<void(std::optional<bool>)> done;
        bool kept = true; // the answer holds for the site from then on
        // Asked by a page in an engine: its number there, and what
        // `ask.asker` watches, until the page says its document is gone.
        std::uint64_t page_number = 0;
        std::shared_ptr<bool const> waits = nullptr;
        std::uint64_t number = 0; // which question of the window's it is
    };

    struct Tab {
        std::vector<HistoryEntry> history;
        std::size_t index = 0;
        // The same places as the page's scripts and its frames know them:
        // made from the entries when there is none (session_of).
        std::shared_ptr<bindings::SessionHistory> session;
        // The number extensions know the tab by: given the first time one is
        // asked for (tab_id), and the tab's from then on.
        std::uint64_t id = 0;
        // A page that is in no tab of the strip: an extension's background,
        // or its popup. It has an engine of its own however the tabs' pages
        // are kept.
        bool side = false;
        // A page that is shown in a frame of another page's (a frame of
        // another site than that page's, FramedPage): what it is told of
        // where it is, and the room the frame gives it. A `side` page too.
        std::optional<begin::Page::Framed> framed;
        Rect frame_room { 0, 0, 300, 150 };
        // In that page: the links to the window that holds its frame and to
        // the tab's page (null: the same one).
        std::shared_ptr<bindings::OpenerLink> embedder_link;
        std::shared_ptr<bindings::OpenerLink> embedder_top_link;
        // In a page: its frames whose documents are pages of their own, each
        // by a number the page gives it once (asks::FrameGoes): the element
        // the frame is, and the link its window is reached by.
        struct AwayFrame {
            dom::Element const* container = nullptr;
            std::shared_ptr<bindings::OpenerLink> link;
        };
        std::map<std::uint64_t, AwayFrame> away_frames;
        // And the mark each of them is drawn as (DrawnFrame::away), which
        // the painting leaves open a place for.
        std::unordered_map<Bitmap const*, std::uint64_t> away_marks;
        // In the window: where the page's picture is open for them, as the
        // page last said (said::FramePlace).
        std::vector<said::FramePlace> frame_places;
        // What the window last told the page of the pointer and the wheel,
        // the newest last: what the page may pass on to a frame
        // (asks::ToFrame). And the page in a frame that what the reader
        // types goes to: 0, the tab's own page.
        std::deque<std::vector<std::uint8_t>> pointer_told;
        std::uint64_t keys_to_frame = 0;
        // In a page: the frame the pointer is over, the one a button went
        // down in, and the one that was last pressed in (0: none).
        std::uint64_t away_hovered = 0;
        std::uint64_t away_pressed = 0;
        // A side page an extension asked for to do what its service worker
        // cannot (the offscreen API): shown nowhere, and no background.
        bool offscreen = false;
        // The sign-in an extension opened the page for (AuthFlow); 0: none.
        std::uint64_t flow = 0;
        // An extension's popup: a side page that is shown, in a panel under
        // the extension's button. `panel_room` is the room its page is laid
        // out in, and the two after it what its document asks for, as the
        // page last said (both in the frame's pixels).
        bool panel = false;
        bool docked = false; // a panel that is the extension's side panel
        Rect panel_room { 0, 0, 25, 25 };
        layout::ContentWidths content_widths; // a popup's document's, as last laid out
        int panel_wants_width = 0;
        int panel_wants_height = 0;
        // The page's place on the extensions' bus, while it is an
        // extension's: the events left for it are handed to its realm.
        std::shared_ptr<ExtensionMember> extension_member;
        // The extensions whose scripts run in this page, each in a script
        // world of its own over the page's document (bindings::Realm::world)
        // with a place of its own on the bus. The worlds are the page's
        // realm's, and go with it. (So is a frame that shows a page of an
        // extension's own: its realm is the world, under a name no
        // extension's scripts have.)
        struct ContentWorld {
            std::string extension;
            std::shared_ptr<ExtensionMember> member; // null for one that may send and hear no messages
            bindings::Realm* world = nullptr;
            bindings::Realm* frame = nullptr; // the frame whose document it is over; null: the page's own
            bool prepares = false; // the extension's user_scripts.api_script has run in it
        };
        std::vector<ContentWorld> content_worlds;
        // The documents of the page that extensions' own scripts have gone
        // into since each extension started (the extension, the document),
        // and how often one that was there has stopped since the page came:
        // what it runs once started again is a world of its own.
        std::set<std::pair<std::string, std::string>> scripted;
        std::map<std::string, int, std::less<>> extension_stops;
        // The page's frames as extensions know them: each by a number of
        // its own from 1 — the page's own document is frame 0 — which it
        // keeps through every document it shows; and the frame each of
        // their documents is in.
        std::map<dom::Element const*, std::uint64_t> frame_numbers;
        std::map<dom::Document const*, std::uint64_t> frame_of_document;
        // Each frame that has a document now, by its number: the document's
        // address, and the number of the frame its container lies in (0:
        // the tab's own document). What webNavigation.getAllFrames tells.
        struct FrameSeen {
            std::string url;
            std::uint64_t parent = 0;
            dom::Document const* document = nullptr;
            std::string document_id = {};
            bool failed = false; // what was to be shown did not come
            bindings::Realm* realm = nullptr;
            dom::Element const* holder = nullptr;
            std::shared_ptr<net::StopWhenGone> requests = {}; // its document's
        };
        std::map<std::uint64_t, FrameSeen> frames_seen;
        // The requests of the document the tab shows, and those of the load
        // on its way and of the document it brings: they end with it.
        std::shared_ptr<net::StopWhenGone> requests;
        std::shared_ptr<net::StopWhenGone> coming_requests;
        // Scripts extensions sent into the page that have not all come to
        // something yet: each of the documents they are in, and what it said.
        struct RunningInjection {
            struct Part {
                std::uint64_t frame = 0;
                std::string document;
                bool said = false;
                std::string result = {};
                std::string error = {};
            };
            std::uint64_t number = 0;
            bool tabs_api = false;
            bool chrome = true;
            std::vector<Part> parts;
            std::function<void(std::string const& result, std::string const& error)> say;
        };
        std::vector<std::shared_ptr<RunningInjection>> injections;
        // And those sent while the tab's first page was still on its way.
        std::vector<Injection> injections_waiting;
        // In the shell: the answers of those sent to the page's engine that
        // it has not come to yet, by their replies. If it goes first, they
        // say so.
        std::map<std::uint64_t, std::shared_ptr<PageAnswer>> injections_sent;
        // Frames whose next document has been asked for and told of, and
        // of them the ones it did not come for (webNavigation).
        std::set<std::uint64_t> frames_on_their_way;
        std::set<std::uint64_t> frames_failed;
        // And the tab's own: the document as extensions name it, whether it
        // stands for a failed load, whether extensions were told of it and
        // whether it has loaded; the load on its way, and how it was come by.
        std::string document_id;
        std::string coming_document; // of the document a load on its way will bring
        bool document_failed = false;
        bool document_told = false;
        std::optional<net::Url> on_its_way;
        std::string arrives_by = "link";
        std::vector<std::string_view> arrives_with;
        bool sent_on_by_script = false; // the page left before it had loaded, or was put in another's place
        std::string_view sent_as; // "form_submit" or "reload", when its page sent it so
        bool traversing = false; // back or forward
        // The places on the extensions' bus of frames whose documents are an
        // extension's own, by the document, from when one is opened until
        // its realm is there to hear of events (it is in content_worlds then).
        std::map<dom::Document const*, std::shared_ptr<ExtensionMember>> frame_members;
        std::uint64_t frames_numbered = 0;
        net::Url content_url; // the address the page's scripts were chosen by
        // The tab's sessionStorage, an area per origin, which its pages keep
        // through navigations and reloads (HTML §12.2.2) and which goes with it.
        std::shared_ptr<std::map<std::string, bindings::StorageArea>> session_storage
            = std::make_shared<std::map<std::string, bindings::StorageArea>>();
        // Where an engine holds the page: what those were when the tab last
        // left a page of the web for one of the browser's own.
        std::vector<asks::GoElsewhere::Area> session_kept;
        // And the documents of its history those pages had, each given back
        // to a page of the site it is of. They are not opened here.
        struct KeptPage {
            asks::GoElsewhere::Kept is;
            std::string site;
        };
        std::vector<KeptPage> pages_kept;
        // The page the tab is leaving for one of the other kind (PageKind):
        // it lives until that one has arrived, and is the tab's again if the
        // load brings none (settle_left).
        struct Left {
            std::shared_ptr<Engine> engine;
            std::map<std::uint64_t, std::shared_ptr<PageAnswer>> injections_sent;
            std::shared_ptr<Bitmap const> favicon;
            std::string favicon_key;
            Profile profile;
            bool load_over = false; // the load has ended, and brought no page
            std::string from = {}; // the address it showed
        };
        std::optional<Left> left;
        // In a shell whose pages live in engines, the engine this tab's page
        // is in — made the first time the page is needed — and everything
        // below that is a page's stays empty: the history above, the
        // container, the status and the icon are then a mirror of what the
        // engine last said (hear).
        std::shared_ptr<Engine> engine;
        // window.open's ties (bindings::OpenerLink): to the page that opened
        // this tab, which its documents' window.opener stands for; and to the
        // windows this tab's pages opened, which reach its document of the day.
        std::shared_ptr<bindings::OpenerLink> opener_link;
        std::vector<std::shared_ptr<bindings::OpenerLink>> opened_links;
        // The site of the page that opened it, whose the blank one there is.
        std::string begins_as;
        // The site whose page here has asked to show notifications, while
        // the reader has not answered: the question's bar is this tab's.
        std::string permission_ask;
        std::uint64_t permission_ask_number = 0; // which question of the window's it is
        // Its page's questions for a camera, a microphone or a screen, in
        // the order asked, and what it is recording with now.
        std::vector<CaptureQuestion> capture_questions;
        bindings::CaptureUse recording;
        // What the document here has asked of the reader with alert() and
        // its like: how many times, and whether they had enough of it.
        int dialogs_asked = 0;
        bool dialogs_silenced = false;
        // The page would have the reader asked before it is left, as it last
        // said (Said); the reader has asked for its tab to close and the
        // page has not answered; it may close with the window.
        bool guards_leaving = false;
        bool close_asked = false;
        bool close_agreed = false;
        // The reader said this page may be left, for the load that follows.
        bool leave_agreed = false;
        // The misspelled words of the rich editor with the focus: each a
        // part of one text node, UTF-16 offsets as the DOM counts them; and
        // what they were found for (the host, its document's changes and
        // selection), so that they are found again only when those move.
        struct EditorMisspelling {
            dom::Node const* node = nullptr;
            std::uint32_t from = 0;
            std::uint32_t to = 0;
            std::u32string word;
        };
        std::vector<EditorMisspelling> editor_misspelled;
        dom::Element const* editor_spelled_host = nullptr;
        std::uint64_t editor_spelled_tree = ~std::uint64_t { 0 };
        std::uint64_t editor_spelled_selection = ~std::uint64_t { 0 };
        bool page_fullscreen = false; // of that mirror: an element of the page is shown full screen
        bool page_modal = false; // a menu of the page's is open, or its link hints
        bool page_menu_open = false;
        std::string page_find_status;
        platform::Cursor page_cursor = platform::Cursor::Arrow;
        std::optional<Rect> page_text_input;
        std::optional<FieldMessage> page_field_message; // what is told beside a field of the page's
        std::optional<PickerTold> page_picker; // the picker a control of the page's has open
        Profile page_profile;
        Browser::EngineAccount page_account;
        bool page_loading = false;
        // What extensions are told of the tab beside its page: the window
        // it belongs to (extension_windows), the tab it was opened from, when it
        // was last in front, and what an extension set on it.
        std::uint32_t window = 1;
        std::uint64_t opener_tab = 0;
        bool returns_to_opener = false; // closed in front, it gives way to its opener or what that opened
        double last_in_front = 0; // milliseconds of the wall clock
        bool highlighted = false; // chosen beside the one in front
        bool may_discard = true;
        int zoom_mode = 0; // 0 automatic, 1 the extension's to do, 2 none
        double zoom_said = 1; // the level an extension gave, exactly as it said it
        // The loads the shell sent the page's engine and those the engine
        // has taken up (Said::loads_heard): with one still on its way there
        // the tab is loading, whatever the engine said last. And every load
        // the tab has begun, so that one over at once is not missed.
        std::uint64_t loads_sent = 0;
        std::uint64_t loads_heard = 0;
        std::uint64_t loads_begun = 0;
        std::string load_address; // where the one on its way goes
        // The page's accessibility tree, while an assistive tool is there
        // (serve_accessibility). It reads the document, so it goes first:
        // declared ahead of the realm and the document, so that the
        // move-assignment that closes a tab ends it before them; ended by
        // the destructor below and by render before a document is replaced.
        std::unique_ptr<PageAccessibility> accessibility;
        // The page's scripts and the page. The realm's wrappers point into
        // the document, so on every path that ends a tab the realm must go
        // first. Move-assignment runs the members forward — closing a tab
        // that is not the last one assigns its right-hand neighbour over it —
        // so the realm is declared first and the old one ends before the old
        // tree is freed. Destruction runs the members backwards, which the
        // destructor below settles by ending the realm itself. (With the
        // document first, the smoke script's close-tab 0 freed a tree while
        // its realm still held wrappers into it; the sanitizer lane caught it.)
        std::unique_ptr<bindings::Realm> realm;
        std::unique_ptr<dom::Document> document;
        // The origin of the last document, when the reader had acted on it:
        // the next one of that origin may play sound by itself.
        std::string activated_origin;
        // The page's Content Security Policy: from the entry's headers and
        // the document's <meta> elements, asked about everything the page
        // fetches, runs and applies. Shared with the closures that fetch
        // for the page, so a tab may move in the vector under them.
        std::shared_ptr<net::ContentSecurityPolicy> policy;
        // The scripts of the document on its way, parsed off the page.s
        // thread as they arrive (js/ScriptPreparer.h): made by the first scan
        // that asks for a script, handed to the page's interpreter when its
        // realm is made.
        std::shared_ptr<js::ScriptPreparer> scripts_ahead;
        // Its pictures likewise: decoded on the loader's threads as they come,
        // taken by the passes over its pictures. One per page.
        std::shared_ptr<PictureDecodes> pictures_ahead = std::make_shared<PictureDecodes>();
        // The container the tab is in: its cookie jar and its storage are
        // that container's, kept apart from every other's. Empty for the
        // default container.
        std::string container;
        // Pinned: an icon alone at the strip's left, with no close button,
        // that "close the others" leaves standing. The pinned tabs are
        // always the strip's first tabs, in a row.
        bool pinned = false;
        // When the reader last had it in front, on a count that only goes
        // up: what Ctrl+Tab goes by where the settings have it go through
        // the tabs by recent use.
        std::uint64_t seen = 0;
        // The realm's mutation count the styles and layout below reflect;
        // when the realm has moved on, they are computed again before use.
        std::uint64_t page_mutations = 0;
        std::uint64_t unseen_mutations = 0; // the count load_unseen_sheets() last looked at
        // And the realm's count of changes its animations made to styles
        // alone, read at the same time (Realm::style_mutation_count).
        std::uint64_t page_style_mutations = 0;
        // The boxes its layouts keep from one to the next (layout::LayoutCache).
        std::shared_ptr<layout::LayoutCache> layout_cache = std::make_shared<layout::LayoutCache>();
        // The pictures that layout was given, by element: what came since is
        // dropped from the boxes kept.
        std::unordered_map<dom::Element const*, Bitmap const*> laid_pictures;
        // And the count its title was last read at, for a tab that is not
        // the one shown: its styles and layout wait until it is, its title
        // in the strip does not (keep_title).
        std::uint64_t title_mutations = 0;
        std::vector<std::string> console; // the page's console output, oldest first
        // One line more, the oldest let go of past five hundred, and one of
        // a page's that has no end cut where nobody reads on.
        void log(std::string line)
        {
            constexpr std::size_t longest = 64u * 1024u;
            if (line.size() > longest) {
                std::size_t end = longest;
                while (end > 0 && (static_cast<unsigned char>(line[end]) & 0xC0) == 0x80)
                    --end;
                line.resize(end);
                line += "\u2026";
                line.shrink_to_fit();
            }
            if (console.size() >= 500)
                console.erase(console.begin());
            console.push_back(std::move(line));
        }
        std::vector<css::SheetSource> sheets; // the page's stylesheets, kept so a resize can restyle
        // The text of each fetched sheet as it was decoded, by the sheet's
        // URL, with the size and a hash of the bytes it came from: the same
        // bytes on the next collection are the same text, undecoded.
        struct KeptSheetText {
            std::size_t size = 0;
            std::uint64_t hash = 0;
            std::shared_ptr<std::string const> text;
        };
        std::map<std::string, KeptSheetText> sheet_texts;
        // The sheets and fonts that did not arrive, by kind and URL: a
        // collection asks for every sheet of the page again, and one that
        // failed is not asked for a second time — a browser fetches a
        // link's sheet once, and a server that said 429 is not helped by
        // being asked at every restyle.
        std::set<std::string> sheet_failures;
        std::string sheet_signature; // which elements carried them, so a script change elsewhere keeps them
        std::uint64_t styled_states = 0; // the document's state_version the styles were computed at
        std::vector<text::PageFont> fonts; // the fonts its @font-face rules brought along
        std::optional<css::StyleSet> style_set; // the sheets compiled for style_media
        css::MediaContext style_media;
        css::StyleMap styles;
        css::StyleRecord style_record; // what the next restyle needs to compute only what changed
        layout::ImageMap images; // the page's pictures, decoded
        // The source each <img> in `images` was had for, so that a source a
        // script changes afterwards is fetched again (and heard of again).
        std::unordered_map<dom::Element const*, std::string> image_sources;
        // The sheet each <link rel=stylesheet> was last heard of for: a link
        // inserted, or given another href, hears of its sheet again.
        std::unordered_map<dom::Element const*, std::string> link_sheets;
        // Where each picture fetched for the page came from, by the source
        // asked for, for a canvas that draws one and must know whether it
        // is the page's own. Shared with the fetchers, as the policy is.
        std::shared_ptr<PictureOrigins> picture_origins = std::make_shared<PictureOrigins>();
        // The video elements whose pictures are in `images`, with the bitmap
        // and the frame last seen of each (bindings::VideoFrame), and where
        // the last whole paint put each picture in the content area.
        std::unordered_map<dom::Element const*, std::pair<std::uint64_t, std::uint64_t>> videos_seen;
        // Those of them that are canvases, each with the bitmap the layout
        // holds of it and the drawing that bitmap shows now; and those the
        // window lays over the page itself (refresh_planes), whose new
        // drawings are nothing for the page to paint.
        struct CanvasSeen {
            std::shared_ptr<Bitmap const> bitmap;
            std::uint64_t frames = 0;
        };
        std::unordered_map<dom::Element const*, CanvasSeen> canvases;
        std::unordered_set<dom::Element const*> canvases_apart;
        // The page's pictures that move (animated GIF, PNG and WebP), by
        // address, and the view they were last looked for in: which of them
        // are in it is asked again when the page has scrolled, been laid
        // out again or gained one (advance_page_pictures).
        // The wallpaper this tab's new-tab page took, as a file: address, and
        // the settings it was taken under: coming back to the tab, or
        // opening the cog's panel, shows the same picture, and another
        // choice of the reader's takes another.
        std::string wallpaper;
        std::string wallpaper_for;
        // How far down the rows of its new-tab page's panel were scrolled
        // when a choice was last made there.
        int new_tab_panel_scroll = 0;
        // And which of the panel's sections shows.
        std::string new_tab_section;
        // How many months from this one its calendar is turned to.
        int new_tab_month = 0;
        MovingPictures moving;
        struct MovingView {
            int scroll_y = -1;
            int height = -1;
            std::uint64_t layouts = 0;
            std::size_t pictures = 0;
            bool operator==(MovingView const&) const = default;
        };
        MovingView moving_view;
        // The media elements laid out with their own controls (gathered
        // after each layout), and when each video's bar goes down while it
        // plays: a few seconds after the pointer last moved over it.
        std::vector<dom::Element const*> media_controlled;
        std::unordered_map<dom::Element const*, double> media_bar_until;
        std::vector<paint::PaintedPicture> painted_pictures;
        // The videos whose pictures this page does not paint: a compositor
        // shows them, from the pipeline that makes them, through the place
        // the painting leaves open for each (ui/PageCompositor.h). By the
        // bitmap the layout holds for the video; and the same bitmaps as
        // the painter is given them.
        std::unordered_map<Bitmap const*, std::shared_ptr<media::PictureSource>> video_pipelines;
        std::vector<Bitmap const*> shown_apart;
        // For the bands of the page kept painted (paint_banded): when each
        // element's style last changed, by a clock of the tab's own, and
        // an epoch that moves when every style may have (a whole restyle).
        std::unordered_map<dom::Element const*, std::uint64_t> paint_stamps;
        std::uint64_t paint_clock = 0;
        std::uint64_t paint_epoch = 0;
        // The elements shown apart as planes, and how many of the stamps
        // were theirs: an animation that moves one stamps it at every
        // frame, which says nothing of the rest of the page.
        std::unordered_set<dom::Element const*> plane_elements;
        std::uint64_t plane_stamps = 0;
        layout::BackgroundImages backgrounds; // the pictures its styles name as backgrounds
        // Whose styles may name a background not had yet: every element's
        // (after a whole restyle, a new page), else the ones the restyles
        // since the last look changed.
        bool backgrounds_of_all = true;
        std::vector<dom::Element const*> backgrounds_of;
        DrawnFrames frames; // its frames' pictures as last drawn, by element
        // The views of frames whose documents have closed since the last
        // layout: out of `frames`, so nothing finds them, and kept until
        // the next layout, as a replaced view is, for a caller that holds one.
        std::vector<std::shared_ptr<FrameView>> closed_views;
        layout::ControlStates controls; // what the user typed and toggled in the page's forms
        layout::LayoutResult layout;
        // The viewport those styles and that layout were made for: the content
        // area's size and the scale. The window changing size lays nothing
        // out: a tab is brought up to date (ensure_fresh) when something is
        // about to read it — the tab in front once a frame, however many
        // sizes the window went through since the last; the others when
        // they are shown, or when their scripts ask where something is.
        int laid_out_width = -1;
        int laid_out_height = -1;
        float laid_out_scale = 0;
        // And for the reader's preferences as they stood (the count of
        // css::page_preferences_changes): dark pages, less motion, fonts.
        std::uint64_t laid_out_preferences = 0;
        std::uint64_t heard_preferences = 0; // and the count its scripts' media queries were last asked at
        std::vector<layout::TextRun const*> runs; // the layout's runs in tree order
        std::vector<layout::Fragment*> busy_bars; // and its progress bars that do not say how far they are
        std::vector<dom::Element const*> busy_frames; // the frames with such bars in them
        std::optional<Selection> selection; // positions into `runs`; dropped with the layout
        // The document's selection version this tab's selection was last
        // made from or given to (Realm::selection_version), so that a
        // script's change to it is drawn.
        std::uint64_t selection_seen = 0;
        std::vector<Match> matches; // the find bar's query in this tab, refreshed with the layout
        std::size_t current_match = 0;
        dom::Node const* inspected = nullptr; // devtools: the node under inspection
        int tree_scroll = 0; // devtools: the first tree line shown
        std::unordered_set<dom::Node const*> tree_toggled; // devtools: the elements folded or unfolded by hand
        bool images_owed = false; // pictures left for a later pass, taken on the next tick
        std::optional<Navigating> navigating; // a load on its way, the tab showing what it showed
        // How often the list of downloads had changed when this tab's
        // downloads page was last drawn: the page is drawn again when the
        // list has changed since.
        std::uint64_t downloads_drawn = 0;
        // The settings' count of changes when the tab's settings page was
        // last drawn: one drawn before a change made elsewhere is drawn again.
        std::uint64_t settings_drawn = 0;
        // The same for its new-tab page: the settings it was last made by.
        std::uint64_t new_tab_drawn = 0;
        std::uint64_t downloads_progress_drawn = 0; // and how much had arrived of what is on its way
        // The page's pictures that were asked for ahead and have not all been
        // taken up yet, and when the last pass over them was: the passes
        // take what has come, a batch at a time, and wait for none.
        std::vector<std::shared_ptr<net::FetchTicket>> pictures_coming;
        std::chrono::steady_clock::time_point pictures_taken_at {};
        bool pictures_asked_ahead = false; // this page's were: its passes wait for none
        // The page's fonts likewise: those still on their way when its
        // sheets were collected, and when the last pass over them was. The
        // page is laid out in the fonts the machine has meanwhile, and
        // again in its own as they come.
        bool fonts_owed = false;
        std::vector<std::shared_ptr<net::FetchTicket>> fonts_coming;
        std::chrono::steady_clock::time_point fonts_taken_at {};
        // A font is fetched when the page's text first needs it: the ones
        // asked for so far, each by the first of its sources; what its
        // waiting fonts ask through (load_font); and what is left of the
        // moment a collection gives its fonts to come from the cache.
        std::set<std::string> fonts_asked;
        std::shared_ptr<text::PageFontLoader> font_loader;
        int font_grace_ms = 0;
        // The bytes of the fonts the page has fetched, by where each came
        // from: a later collection takes them from here and not from the
        // loader again — the cache may not keep a font, and the page's
        // thread would then stand waiting on the network for what it holds.
        std::map<std::string, std::shared_ptr<std::vector<std::uint8_t> const>> font_bytes;
        int scroll_y = 0;
        // How far the reader has moved each box that scrolls, and how much
        // of that the fragment tree already carries: a fresh layout carries
        // none of it, so the two are brought together after every one.
        layout::ScrollOffsets scrolls;
        layout::ScrollOffsets applied;
        layout::ScrollOffset applied_page; // and how much of the page's own scroll it carries
        // Where things were scrolled to when the page was laid out, and
        // whether a box the layout placed by that (an anchored box that may
        // flip, layout::LayoutResult::scroll_placed) has had its scroller
        // moved since: the page is then laid out again before it is read.
        layout::ScrollOffsets laid_scrolls;
        int laid_scroll_y = 0;
        bool scroll_stale = false;
        // The box the keyboard moves — the one the reader last took a wheel
        // or a scrollbar to. Null means the page itself.
        dom::Element const* scroller = nullptr;
        // The frames the reader is inside, by the container that shows each:
        // the one whose document holds the focused control, whose picture is
        // painted again as the control changes; the one the keyboard scrolls,
        // from the last wheel over it; the one the selection is in, with the
        // view the selection's positions index, so a view made again drops it.
        dom::Element const* focus_frame = nullptr;
        // The sequential focus navigation starting point (HTML §6.6.3):
        // where a press on content that takes no focus, or a move to a
        // fragment, left the reader — Tab goes on from there. Checked to be
        // in the page before it is used.
        dom::Node const* focus_start = nullptr;
        dom::Element const* scroller_frame = nullptr;
        dom::Element const* selection_frame = nullptr;
        std::weak_ptr<FrameView> selection_view;
        std::string status;
        // The page's icon, drawn in the tab, and the URL it came from, so a
        // page that changes without changing its icon fetches it once.
        std::shared_ptr<Bitmap const> favicon;
        std::string favicon_key;

        Tab() = default;
        Tab(Tab&&) = default;
        Tab& operator=(Tab&&) = default;
        ~Tab()
        {
            // Before the document, whatever the member order says.
            accessibility.reset();
            realm.reset();
        }

        HistoryEntry const* current() const
        {
            return history.empty() ? nullptr : &history[index];
        }
        HistoryEntry* current() { return history.empty() ? nullptr : &history[index]; }
    };

    // A window a page asked to open, kept until the next tick: the ask
    // comes in the middle of a script the shell is running for a tab, and
    // a tab added then would move every tab under the caller's feet.
    struct PendingWindow {
        std::string container;
        net::Url url;
        std::size_t opener = 0; // the tab whose page asked, as it stood then
        bool to_front = true; // a folder's bookmarks opened all at once stand behind
        std::shared_ptr<bindings::OpenerLink> link; // window.open's, unless noopener
        std::optional<PostedForm> post = std::nullopt; // a form's, submitted into the window
        SentBy by = {};
    };

    // The most of a tab's documents the window keeps, in bytes: the last ones.
    static constexpr std::size_t most_pages_kept = 32u * 1024u * 1024u;
    void keep_pages(Tab& tab, std::vector<asks::GoElsewhere::Kept> pages);
    std::uint64_t pages_committed = 0;

    struct KeptHistory;

    // A tab that was closed, kept so that it can come back where it stood:
    // its history with the pages' bytes, so that nothing is fetched again.
    struct ClosedTab {
        std::vector<HistoryEntry> history;
        std::size_t index = 0;
        std::string container;
        std::size_t position = 0; // where it stood in the strip
        // Its icon, so that the tab wears it the moment it is back.
        std::shared_ptr<Bitmap const> favicon;
        std::string favicon_key;
        bool pinned = false; // it comes back as it was
        // Its pages, where its engine had a thread of its own and left them
        // as it ended (KeptHistory).
        std::shared_ptr<KeptHistory> left = nullptr;
        std::vector<Tab::KeptPage> pages = {};
    };

    // --- A page in an engine of its own ----------------------------------------
    //
    // A shell is whole — the chrome and every tab's page in one, all of it
    // done by whoever calls it — or it is cut in two along the line a tab's
    // page is drawn inside. Cut, the shell the window calls keeps the chrome:
    // the strip, the toolbar, the bars, its menus, the palette, and of each
    // tab what the chrome shows of it — a mirror: its history's addresses
    // and titles, its icon, its status — with the page's picture as it was
    // last painted. The page itself is in an ENGINE: a shell of its own that
    // holds that one tab and draws no chrome, so that everything a page is —
    // its scripts, styles, layout, scrolling, selection, forms, its own menus
    // — is the code it always was, done elsewhere. What the reader does to
    // the page goes to its engine as a job (ask); what the page has to tell
    // comes back as what it says (say, hear) and what it asks of the shell
    // (ask_shell). The shell that keeps the chrome reads nothing of a page.

    // What an engine's page asks of the shell it is a tab of, done the next
    // time the shell takes a step of loading: with the shell, and where the
    // asking tab stands in it by then.
    // A message (ui/PageAsks.h), as its bytes.
    using ShellRequest = std::vector<std::uint8_t>;

    // What an engine says of its page, for the shell's mirror of the tab.
    // What a page says of itself (ui/PageSaid.h).
    using Where = said::Where;
    using Said = said::Said;

    // A closed tab's history with its pages' bytes, left by an engine that
    // has a thread of its own as it ends: there when the tab is asked back
    // after that, and the tab's pages are fetched again when it is not.
    struct KeptHistory {
        std::mutex mutex;
        bool ready = false;
        std::vector<HistoryEntry> history;
    };

    // The engines that have threads of their own, for whoever has to wake
    // them from another thread — a fetch that has its answer, a worker with
    // a word for its page. Outlives the shell, which takes its engines off
    // the list as they go.
    struct PageWakes {
        std::mutex mutex;
        std::vector<std::weak_ptr<Engine>> engines;
    };

    // Which pages an engine shows, where they are kept apart: the browser's own
    // and its extensions', which stay in the window's process, or the web's.
    // A tab that goes from one to the other is given another engine.
    enum class PageKind : std::uint8_t { Web, Own };
    static PageKind kind_of(net::Url const& url);
    // The process the pages of the web are in, and one page's line from the
    // window's end (ui/BrowserServes.cpp); what that process has for its pages
    // (ui/BrowserAway.cpp).
    struct WebProcess;
    struct Served;
    struct PagesHere;
    struct Engine {
        std::optional<PageKind> kind; // none: it shows them all
        // Of a page of the web, where each site has pages of its own: whose
        // it is, and the document on its way to or from it. Null elsewhere.
        std::shared_ptr<loading::PageSite> site;
        std::shared_ptr<loading::HandedOver> handed;
        // Where frames of other sites are pages of their own: the documents
        // of this page's frames that the window keeps for such pages.
        std::shared_ptr<loading::HandedOver> frames_handed;
        std::string theme_taken; // the theme its last download was, under stores_mutex
        // The shell it is a tab of, which keeps what every tab shares: the
        // storage areas and the databases.
        Impl* shell = nullptr;
        // The shell that is the page: one tab, no chrome.
        std::unique_ptr<Browser> browser;
        Impl& page() { return *browser->m_impl; }
        // The page as it was last painted, and how many times it has been:
        // whole, and at all (a video's new picture paints only the video).
        // Where the page's videos are shown by a compositor, the painting
        // has their places open and `patches` is what goes on it there:
        // the two are said together, and counted as a picture each time
        // either is new.
        std::shared_ptr<PagePicture const> picture;
        std::shared_ptr<PicturePatches const> patches;
        // What the window scrolls and moves of `picture` by itself. The two are
        // said in one go: a window that had this one first would take it for an
        // older picture's, and show the page as one that cannot move until it
        // is painted again.
        std::shared_ptr<ScrollPicture const> scroll_picture;
        // The same of the picture the compositor was last given, until it says it.
        std::optional<std::pair<std::shared_ptr<Bitmap const>, std::shared_ptr<ScrollPicture const>>> scroll_submitted;
        std::uint64_t pictures = 0;
        std::uint64_t whole_pictures = 0;
        // With a thread of its own, how the page's pictures get from there
        // to the three above: said as a message, and read from it
        // (ui/PageDrawn.h). `scroll_said` is the page's own of what
        // `scroll_picture` was read from. All of it under `drawn_mutex`,
        // which is taken before `mutex`: the page's thread says pictures,
        // and its compositor's does.
        std::mutex drawn_mutex;
        PictureSender sender;
        PictureReader reader { sender.let_go() };
        // The window's side of the page's cameras and microphones.
        std::shared_ptr<capture::Connection> capture = std::make_shared<capture::Connection>(nullptr);
        // The files the reader has given the page (ui/ChosenFiles.h).
        std::shared_ptr<chosen::Given> given = std::make_shared<chosen::Given>();
        std::shared_ptr<ScrollPicture const> scroll_said;
        // What is shown now, said and read; `scroll`, when the page was
        // painted whole for it, is what the window scrolls of it from now on.
        // Under `drawn_mutex`, which is held until take_drawn has it.
        std::optional<PageDrawn> carried(std::shared_ptr<PagePicture const> shown, std::shared_ptr<PicturePatches const> on_it,
            std::optional<std::shared_ptr<ScrollPicture const>> scroll);
        // The same to a window that is another process.
        void say_away(std::shared_ptr<PagePicture const> shown, std::shared_ptr<PicturePatches const> on_it,
            std::optional<std::shared_ptr<ScrollPicture const>> scroll, bool whole);
        // For the window to find at its next look; under `mutex`.
        void take_drawn(PageDrawn drawn, bool whole);
        // What ends the requests of the page's documents (net/Stopper.h).
        // The page's thread may itself be waiting for one of them, so the
        // shell ends them from its own.
        void follow_requests(std::shared_ptr<net::Stopper> const& stopper)
        {
            std::lock_guard<std::mutex> const lock(stoppers_mutex);
            std::erase_if(stoppers, [](std::weak_ptr<net::Stopper> const& one) { return one.expired(); });
            stoppers.push_back(stopper);
        }
        void stop_requests(bool for_good)
        {
            std::lock_guard<std::mutex> const lock(stoppers_mutex);
            for (std::weak_ptr<net::Stopper> const& one : stoppers) {
                if (std::shared_ptr<net::Stopper> const stopper = one.lock())
                    for_good ? stopper->stop() : stopper->stop_what_runs();
            }
        }
        std::mutex stoppers_mutex;
        std::vector<std::weak_ptr<net::Stopper>> stoppers;
        // What the shell that keeps the chrome has taken of those, and what
        // it last told the page: its size and scale, the bookmarks as they
        // stood, the theme by its count.
        std::uint64_t pictures_taken = 0;
        std::uint64_t whole_pictures_taken = 0;
        std::uint64_t bookmarks_told = ~std::uint64_t { 0 };
        std::uint64_t zoom_told = ~std::uint64_t { 0 };
        // The ties of windows the page has asked to have opened, by the
        // numbers its asks name them by (under the mutex): each is the
        // shell's to take, once.
        std::map<std::uint64_t, std::shared_ptr<bindings::OpenerLink>> links_offered;
        std::uint64_t last_link = 0;
        // What the page has asked of the shell, not yet done.
        // And whether it was the browser's own page that asked.
        struct Heard {
            ShellRequest ask;
            bool of_own_page = false;
            bool by_window = false; // made by what serves the page, and not said by it
        };
        std::vector<Heard> requests;
        // The tab has shown one of the browser's own pages since the shell
        // last heard the page: what it asks may be that page's.
        bool own_page_shown = false;
        // The engine drew the blank page its tab began as, when it was made:
        // the shell's first drawing of that tab is already done.
        bool began_blank = false;
        // Another page is shown until this one's first document has come:
        // nothing is painted before.
        bool follows = false;
        // Which engine this is, and the container its page is in, as the
        // shell made it; and the localStorage areas the page has opened (by
        // their keys, under the shell's stores_mutex).
        std::uint64_t number = 0;
        std::string container;
        std::set<std::string> areas_open;
        // Whether the page was last told it is the one shown.
        bool shown_told = false;
        // Whether anybody can see the page now — it is the one shown, in a
        // window that can be seen — as the shell knows it at this moment:
        // read by what plays the page's moving pictures apart from its
        // painting, on another thread, before every frame.
        std::shared_ptr<std::atomic<bool>> seen = std::make_shared<std::atomic<bool>>(true);

        // --- With a thread of its own -----------------------------------
        // The page's shell is then made, used and ended on that thread and
        // touched by no other; the shell that keeps the chrome reaches it
        // through what is below, all of it under the mutex: the jobs it
        // hands over, what it has told (the page's part of the window, the
        // scale, the bookmarks), and what the page said and painted last.
        bool threaded = false;
        std::mutex mutex;
        std::condition_variable wake;
        std::deque<std::function<void(Browser&)>> jobs;
        bool last_job_is_a_move = false; // of the pointer: the next move takes its place
        bool poked = false; // something it may be waiting for has come
        std::atomic<bool> stopping { false };
        // The reader has taken the tab elsewhere — another address, back,
        // forward, a reload, Stop — while the page's script may still be
        // running: the script ends, so that the page's thread comes to what
        // was asked of it. Set by the shell as it asks, cleared by the
        // page's thread as it begins to do that (leave_script, script_left).
        std::atomic<bool> interrupt { false };
        bool finished = false;
        Rect told_rect;
        float told_scale = 1;
        std::optional<Bookmarks> told_bookmarks;
        // The sites' zoom levels and the level every other site is at.
        std::optional<std::pair<std::map<std::string, int>, int>> told_zoom;
        bool said_new = false;
        Said said;
        // Said in the middle of a turn, before a script of the page's tells
        // an extension something: what the extension asks of the tab next is
        // answered from here, and not from the turn before.
        std::optional<Where> where;
        std::shared_ptr<KeptHistory> leave_history; // where its history goes as it ends
        // The page went full screen (true) or left it (false), said by its
        // thread the moment it did, ahead of the end of its turn.
        std::optional<bool> fullscreen_now;
        std::function<void()> wake_shell;
        std::optional<platform::ScriptThread> thread;
        // Held by the page's thread through each turn of its loop, and by
        // whoever reads the page in place between turns (FrontPage).
        std::mutex turn;
        // Its thread waits for the reader to sign in, its turn given up.
        std::atomic<bool> waits_for_sign_in = false;

        // --- With a process of its own ----------------------------------
        // In the window, which has no `browser` here and no `thread`: the
        // line its page is told things over.
        std::shared_ptr<line::Line> line;
        std::weak_ptr<WebProcess> process;
        bool lost = false; // it ended without being told to; under the mutex
        // Of an extension's pages in its frames, for the shell to answer; and
        // what extensions have asked of the page and wait for (the context and
        // the reply), which nothing else of its is taken for. Under the mutex.
        std::vector<ShellRequest> extension_calls;
        std::set<std::pair<std::uint64_t, std::uint64_t>> replies_awaited;
        // The documents it could not be given, which the window warns of.
        std::shared_ptr<loading::Failures> const failures = std::make_shared<loading::Failures>();
        // Whether the reader opened a file of theirs in it.
        std::shared_ptr<std::atomic<bool>> const reads_files = std::make_shared<std::atomic<bool>>(false);
        // In the page's process: the window.
        std::shared_ptr<PageAway> away;
        std::optional<double> told_clock; // for one with a `line`, where a script moves the clock
        // The next four are for an engine with a `line`.
        void tell_away(std::vector<std::uint8_t> const* news, bool a_move, std::optional<std::pair<std::map<std::string, int>, int>> zooms);
        void leave_away(bool script); // or only its requests
        void end_away();
        void set_seen(bool is); // and for any other
        // What the page said, for the window to find; under the mutex.
        void take_said(Said now);
        void take_where(Where now);
        bool may_ask(door::Question const& question) const;
        // The site it is told the zoom levels and the notification answers
        // of: its own, or the one that a page with none yet is sent to.
        std::string heading;
        // The places in its tab's history that are not its site's, which it
        // has only the numbers of (HistoryEntry::elsewhere): from 1.
        std::vector<HistoryEntry> places;
        // Whether an entry is one that its page may show: its site's, or one
        // that is no site's.
        bool may_be_at(HistoryEntry const& entry) const;
        std::string told_of;
        std::string whose() const { return !site ? std::string() : site->is().empty() ? heading : site->is(); }
        bool may_speak_for(std::string_view origin, char const* what) const { return !site || site->may_speak_for(origin, what); }
    };

    // What the desktop did not take of what it was asked to open: told by
    // whichever thread asked it, and said by the window at its next step.
    struct DesktopAnswers {
        std::mutex mutex;
        std::vector<std::string> refused; // what to say of each
    };

    // What the settings page says of the proxies.
    struct ProxyWords {
        bool overridden = false;
        std::string system; // the system's servers, each by what it is for; empty: none
    };

    // What an engine's page is made from: two messages (ui/PageBeginning.h),
    // and what is still the window's own and reached in place.
    struct Reached {
        std::shared_ptr<Loader> loader;
        std::shared_ptr<bindings::OpenerLink> opener_link;
        std::vector<std::shared_ptr<bindings::OpenerLink>> opened_links;
        std::shared_ptr<std::atomic<std::uint64_t>> moving_frames;
        bindings::WorkerThreads* worker_threads = nullptr;
        std::function<std::shared_ptr<media::VideoPipeline>(std::string const& codec_id, std::span<std::uint8_t const> codec_private, std::string& error)> video_opener;
        std::function<double()> clock;
        std::function<WallTime()> wall_clock;
        std::function<std::int64_t()> unix_clock;
        std::function<WallTime(std::int64_t)> local_clock;
        std::shared_ptr<History> history_store;
        std::shared_ptr<SiteRules> site_rules;
        std::shared_ptr<ext::Store> extensions;
        std::shared_ptr<DownloadList> download_list;
        std::shared_ptr<DownloadManager> download_manager;
        std::shared_ptr<DesktopAnswers> desktop_answers;
        std::function<void(std::string const& path, platform::OpenAs how, std::function<void(bool taken)> done)> file_opener;
        std::shared_ptr<SettingsStore> settings_store;
        std::shared_ptr<NewTabStore> new_tab_store;
        std::shared_ptr<WeatherDesk> weather_desk;
        // The reader's, which the browser's own pages show.
        Bookmarks bookmarks;
    };
    struct EngineSetup {
        std::vector<std::uint8_t> page; // begin::Page
        std::vector<std::uint8_t> own_pages; // begin::OwnPages
        Reached reached;
    };

    // The pages' engines each have a thread of their own: this shell's
    // caller — the window's thread — hands them jobs and never waits.
    bool page_threads = false;
    // And show the browser's own pages and the web's apart (PageKind).
    bool pages_by_kind = false;
    // And the web's in a process of their own, where one can be had.
    bool pages_away = false;
    std::pair<int, int> caret_blink_told { -1, -1 }; // to the pages that are away (line::Looks)
    std::shared_ptr<WebProcess> web_process;
    std::vector<std::shared_ptr<Served>> served;
    bool begins_away(Tab const& tab, Engine const& engine) const;
    // The window's part of a link between two windows whose pages are both in
    // the process: its name there, and who says that one of them closed.
    std::shared_ptr<bindings::OpenerLink> link_away(Engine const& engine, std::uint64_t number);
    // What the window keeps of such a link, for when the two are in different
    // processes (BrowserLinks.cpp): what each side's document said of itself,
    // and what waits for a side that has none yet. The opener's side is 0.
    struct LinkBetween {
        std::string opener_origin;
        std::uint8_t opener_policy = 0;
        bool severed = false;
        bool disowned = false;
        std::uint64_t there[2] = { 0, 0 }; // the engine whose document is there
        struct Held {
            bindings::WindowDeed deed;
            std::weak_ptr<WebProcess> from;
        };
        std::deque<Held> held[2];
        std::size_t held_bytes[2] = { 0, 0 };
        // What the page at each side was told last of the other.
        struct Told {
            std::uint64_t engine = 0;
            bool away = false;
            bool severed = false;
            bool disowned = false;
            bool operator==(Told const&) const = default;
        };
        Told told[2];
    };
    static constexpr std::size_t most_held_for_window = 64u << 20;
    std::map<bindings::OpenerLinkName, LinkBetween> links_between;
    Tab* tab_at(bindings::OpenerLinkName name, bool opened);
    // Tells the pages of a link where the other is, where that has changed.
    void see_to_links();
    void hear_window_deed(std::size_t at, std::shared_ptr<Engine> const& engine, asks::DoToWindow& asked);
    void pass_to_window(bindings::OpenerLinkName name, LinkBetween& link, int side);
    bindings::OpenerLinkState link_state(bindings::OpenerLink const& is) const;
    // Which process each end of a channel between two is in.
    struct PortRoutes;
    std::shared_ptr<PortRoutes> port_routes;
    bool move_ports(std::vector<bindings::PortEnd> const& ports, std::shared_ptr<WebProcess> const& from, std::shared_ptr<WebProcess> const& to);
    // In a page's process: what it does to a window in another is said to
    // this one's, and what is done to its own comes from there.
    void link_up(std::shared_ptr<bindings::OpenerLink> const& link, bool opened);
    std::pair<std::shared_ptr<bindings::OpenerLink>, bool> link_called(bindings::OpenerLinkName name) const; // and whether its window is the opened one
    void done_to_window(news::DoneToWindow told);
    void link_is(news::LinkIs const& told);
    std::shared_ptr<bool> const here_still = std::make_shared<bool>(true);
    // Where sites are kept apart, the process that each one's pages are in.
    struct SiteProcesses;
    std::shared_ptr<SiteProcesses> site_processes;
    void each_process(std::function<void(WebProcess&)> const& job) const;
    // One more, which a page that needs a process of its own begins in at once:
    // made when the pages there are have loaded.
    std::shared_ptr<WebProcess> spare_process;
    bool spare_wanted = false;
    std::shared_ptr<WebProcess> start_process();
    std::shared_ptr<WebProcess> take_spare_process();
    void keep_spare_process();
    bool begin_away(std::shared_ptr<Engine> const& engine, EngineSetup const& setup, Rect const& rect, loading::Desk::Of whose);
    void tell_looks();
    // Whether an assistive tool is there, once it is otherwise than before.
    void tell_assisted();
    static bool pages_split_off(); // whether there is a process for them to be in
    // SASHFOLD_PRELUDE's script (BrowserRealm.cpp), read once.
    static std::string const& prelude();
    static void ready_for_pages(bool system_fonts); // in the process that the pages' are copies of
    // What there is of extensions, to every page that has a process.
    struct ExtensionsTold;
    std::shared_ptr<ExtensionsTold> extensions_told;
    void let_go_of_served();
    void end_away();
    void page_lost(Tab& tab);
    // A page on a thread of its own has its videos shown by a compositor on
    // another (ui/PageCompositor.h); and what makes a video into pictures,
    // where a test gives a decoder of its own.
    bool video_layers = true;
    std::function<std::shared_ptr<media::VideoPipeline>(std::string const& codec_id, std::span<std::uint8_t const> codec_private, std::string& error)> video_opener;
    // How an engine's thread says the shell has something to hear.
    std::function<void()> wake_window;
    std::shared_ptr<PageWakes> page_wakes = std::make_shared<PageWakes>();
    // The engines of tabs that are gone, until their threads have ended.
    std::vector<std::shared_ptr<Engine>> leaving;
    // The storage areas and the databases are asked for by every page's
    // thread.
    mutable std::mutex stores_mutex;
    // An engine's page: the count of the bookmarks as they stood when the
    // shell and the page last agreed on them.
    std::uint64_t bookmarks_known = ~std::uint64_t { 0 };
    // And the icon it said last; none before the first.
    std::optional<std::shared_ptr<Bitmap const>> icon_said;

    // This shell keeps the chrome, and each tab's page is in an engine.
    bool pages_in_engines = false;
    // An engine's page: its last picture for the window to scroll, and how
    // many of the window's wheel steps it has taken.
    std::shared_ptr<ScrollPicture const> painted_scroll;
    std::uint64_t wheels_applied = 0;
    // The page around the view as painted, in bands by page row (as an
    // engine keeps its tiles): each with the content generation it was
    // painted at and when. A band of the view whose generation is the
    // page's now is shown as it is, not painted again; the bands off the
    // view are painted again a few at a time, nearest first, while any is
    // behind (tall_pending), never all at once.
    struct TallBand {
        BandPicture picture;
        std::uint64_t epoch = 0; // tall_epoch then
        std::uint64_t signature = 0; // paint::band_signatures then
        double painted_at = 0;
    };
    static constexpr int tall_band_rows = 128;
    // How long a band of the view is shown as kept before it is painted
    // again regardless: what changed the page without saying so shows by
    // then.
    static constexpr double tall_band_trust_ms = 5000;
    std::map<int, TallBand> tall_bands;
    int tall_width = 0;
    bool tall_pending = false;
    // The last painting of the page was drawn on the GPU in parts, and is
    // not in `frame`: `painted_scroll` is all there is of it.
    bool painted_in_parts = false;
    // Its pictures are said by a compositor of videos (PageCompositor), one
    // whole picture after another.
    bool said_by_compositor = false;
    // The page's boxes shown apart as planes (refresh_planes): what is kept
    // of each from one painting to the next, by its element — a move along
    // the page lays the page out again, so its box is another every time.
    struct KeptPlane {
        dom::Element const* element = nullptr;
        // Where it is over time, and what that was worked out from.
        std::shared_ptr<PlaneMotion const> motion;
        std::uint64_t motion_key = 0;
        double sampled_to_ms = 0; // the document's time of the last sample
        Rect reach; // the box around every place the motion takes it, page px
        // Whether it can be shown apart: nothing that paints after it paints
        // where it goes. Asked again when `probe_key` moves.
        bool safe = false;
        std::uint64_t probe_key = 0;
        std::optional<Rect> clip; // what it is painted through, page px
        std::size_t order = 0; // its place among the planes, as they paint
        // Its picture, and what that was painted from.
        std::shared_ptr<Bitmap const> picture;
        double offset_x = 0;
        double offset_y = 0;
        std::uint64_t signature = 0;
        std::uint64_t epoch = 0;
        // Its style when its picture's number was last given, and that
        // number: moved when the style changes in more than what moves it.
        std::shared_ptr<css::ComputedStyle const> style_seen;
        std::uint64_t seed = 1;
        // A canvas in place of a box an animation moves: the bitmap the
        // layout holds of it, which the painter leaves out of the page, and
        // the drawing `picture` is a copy of. It stays where the page would
        // have drawn it (`motion` is that one place), scaled into it.
        std::shared_ptr<Bitmap const> canvas;
        std::uint64_t canvas_frames = 0;
        bool solid_edges = false;
    };
    std::vector<KeptPlane> kept_planes;
    // A canvas shown apart has a new drawing, and nothing else of the page
    // changed: the window is handed it without a painting (Browser::frame).
    bool plane_pictures_dirty = false;
    void refresh_plane_pictures();
    // A copy of a canvas's bitmap as it stands, which the page goes on
    // writing in: what is shown of it apart.
    std::shared_ptr<Bitmap const> canvas_picture(Bitmap const& now);
    // Whether one of the page's canvases cannot be shown apart, as
    // refresh_planes last found: it is the page's to paint, as a video is.
    bool canvases_in_page = false;
    std::uint64_t planes_fold = 0; // which boxes are apart, folded into tall_epoch
    double planes_frame_ms = 0; // the host's time of the page's frame, for its planes
    std::vector<ShownPlane> painted_planes; // as the last painting had them, for its ScrollPicture
    // The window: the time it last showed the planes of the page in front at.
    std::optional<double> planes_shown_at;
    // The page's boxes that scroll with their contents shown apart
    // (refresh_scrollers), by element: whether each can be, asked again when
    // `probe_key` moves, and its contents' bands as painted.
    struct KeptScroller {
        dom::Element const* element = nullptr;
        std::uint64_t number = 0; // what the window knows the box by (ShownScroller::key)
        bool apart = false;
        // What the answer was asked for: the box's shape, the page's state,
        // and what the page painted around the box (its bands there, as
        // paint_banded last signed them: `around_now`), with when.
        std::uint64_t probe_shape = 0;
        std::uint64_t probe_state = 0;
        std::uint64_t around_now = 0;
        std::uint64_t around_probed = 0;
        double probed_at_ms = -1e18;
        std::optional<Rect> clip; // what its contents are painted through besides its scrollport, page px
        std::map<int, TallBand> bands; // by the band of its contents
        int width = 0; // the width the bands were painted at
        std::shared_ptr<Bitmap const> thumb; // its bar's thumb, at the size it has
        std::shared_ptr<Bitmap const> thumb_across; // and that of the bar across its foot
    };
    // A scrolling box's bar, for the window to draw: what ShownScroller
    // holds of it, from where the painter would draw it.
    static void say_bar(ShownScroller& shown, KeptScroller& kept, layout::Fragment const& box);
    // A picture for the window to draw: an engine's page paints it in the
    // memory the two share. `fill` none: whatever that memory holds, for who
    // paints every pixel. And one painted elsewhere, brought there.
    std::shared_ptr<Bitmap> bitmap_to_show(int columns, int rows, std::optional<Color> fill);
    std::shared_ptr<Bitmap const> to_show(std::shared_ptr<Bitmap const> painted);
    std::vector<KeptScroller> kept_scrollers;
    std::uint64_t scrollers_numbered = 0;
    std::uint64_t scrollers_fold = 0; // which boxes' contents are apart, folded into tall_epoch
    std::vector<ShownScroller> painted_scrollers; // as the last painting had them
    // The window: the wheel steps it sent that it took for a box of the
    // page in front, by number, with the box and how far each moves it.
    struct InnerWheel {
        std::uint64_t step = 0;
        std::uint64_t key = 0;
        int delta = 0;
    };
    std::deque<InnerWheel> inner_wheels_sent;
    // The fixed boxes painted apart (and the sticky ones with them), for
    // the epoch and the signature of what is painted apart they were
    // painted at.
    std::shared_ptr<Bitmap const> fixed_boxes;
    std::uint64_t fixed_boxes_generation = 0; // tall_epoch then
    std::uint64_t fixed_boxes_signature = 0; // the apart signature then
    std::uint64_t tall_apart_signature = 0; // the last paint_banded's
    std::unordered_set<layout::Fragment const*> sticky_apart;
    std::uint64_t sticky_apart_layouts = ~std::uint64_t { 0 };
    layout::Fragment const* sticky_apart_root = nullptr;
    // The window: the wheel steps it sent the page in front, by number,
    // with how far each moves the page, until the page's picture says it
    // took them; the picture to scroll, taken with the page's picture.
    std::deque<std::pair<std::uint64_t, int>> wheels_sent;
    std::uint64_t wheels_numbered = 0;
    std::shared_ptr<ScrollPicture const> shown_scroll;
    // A wheel step glides there, as every browser scrolls a wheel's notch:
    // from where the page was shown to where the steps take it, easing out
    // over smooth_scroll_ms, a step that comes meanwhile starting again
    // from where the glide had got to.
    struct SmoothScroll {
        double from = 0;
        double to = 0;
        double started_ms = 0;
        bool running = false;
    } smooth;
    static constexpr double smooth_scroll_ms = 150;
    // This shell is an engine's: the page of one tab of `engine_shell`.
    Engine* engine_self = nullptr;
    // The same, to be woken from another thread safely: set on the engine's
    // own thread (run_engine).
    std::weak_ptr<Engine> engine_weak;
    // An engine's page: whether its tab is the one in front in the shell it
    // belongs to. What a whole shell does for its tab in front only — the
    // pictures and fonts taken up as they come, the styles and layout kept
    // fresh — an engine does only while its page is shown.
    bool page_shown = true;
    // What this engine's page asks of its shell, until the shell hears.
    std::vector<ShellRequest> shell_requests;
    // The profile of the engines that are gone, so that what the shell has
    // done since it started never counts backwards.
    Profile retired_profile;
    mutable Profile reported_profile;
    // The picture of the page in front that the frame is painted with: the
    // one last taken from its engine, and whose engine that was.
    std::shared_ptr<PagePicture const> shown_picture;
    std::shared_ptr<PicturePatches const> shown_patches; // what its compositor puts on it: its videos
    Engine const* picture_of = nullptr;
    // The engine whose page asked for the theme being put on, which has it
    // on already: not told again.
    Engine* theme_told_by = nullptr;
    // The page's picture changed since the frame was painted — and whether
    // the page was painted whole for it, or only a video's new picture was.
    bool content_dirty = false;
    bool content_whole = false;
    // The buttons that went down on the page and are still held, a bit
    // each: their coming up is the page's to hear, and while the left one
    // is held the pointer's moves are the page's, wherever they go.
    int page_buttons = 0;
    // The pointer was last over the page: leaving it is told to the page.
    bool pointer_on_page = false;

    enum class Hover {
        None,
        Back,
        Forward,
        Reload,
        Home, // the toolbar's Home button, while the settings show one
        SiteButton, // the dot at the address bar's left end: what is known of the site
        Reader,
        Star, // bookmark this page
        ExtensionButton, // an extension's button on the toolbar, by hover_index
        NewTab,
        Tab,
        TabClose,
        Address,
        ZoomChip, // the page's zoom, in the address bar while it is not the usual
        Suggestion, // a row of what the address bar offers: hover_index says which
        Downloads, // the toolbar's downloads button
        FindBox,
        PermissionAllow, // the buttons of a page's question
        PermissionBlock,
        PermissionClose,
        PermissionBar, // the bar itself, off its buttons
        DevtoolsTree,
        DevtoolsPanel,
        DevtoolsEdge, // its top edge, which is dragged
        Content,
        Minimize,
        Maximize,
        WindowClose,
        DragHandle,
        Palette, // the command palette's own box
        PaletteRow, // one of its commands, hover_index says which of the rows shown
        MenuButton, // the main menu's button in the toolbar
        Menu, // an open menu's box, off its rows
        MenuRow, // an item that can be chosen: hover_level says which menu, hover_index which item
        MenuScroll, // a strip that scrolls a menu with more rows than room: hover_index 0 up, 1 down
        Bookmark, // one on the bar: hover_index says which of those shown
        BookmarksOverflow, // the chevrons at the bar's right end
        BookmarksBar, // the bar, off its bookmarks
    };

    Loader& loader;
    // The same, for whoever goes on with it after the page (a worker): a page
    // on a thread of its own has one that asks the window's (ui/LoaderDoor.h).
    std::shared_ptr<Loader> loader_kept { std::shared_ptr<void>(), &loader };
    // The threads that wait for what such pages load.
    std::shared_ptr<loading::Errands> errands = std::make_shared<loading::Errands>();
    // What the lists hide on the host of the page there is, and of which page.
    std::string hidden_of;
    std::vector<std::string> hidden;
    // The window's frame, when the shell draws it (see Browser::WindowRequest).
    bool window_controls = false;
    Browser::WindowRequest window_request = Browser::WindowRequest::None;
    Theme theme; // the theme drawn with: base_theme scaled to the display
    Theme base_theme; // the theme as written
    // A surface's pictures as the theme file lists them, front to back,
    // decoded when the theme is put on — one that cannot be had is left
    // out and said so in theme_problems — and the whole stack as it lies
    // over the header at this window's width and scale, laid out the first
    // time it is painted and kept until one of those changes: a paint
    // composites one bitmap, however many pictures and tiles made it.
    struct ThemeLayers {
        struct Layer {
            Bitmap picture;
            ThemePicture how;
            std::optional<Bitmap> scaled; // the picture at `scaled_for` device px per CSS px, when that is not 1
            float scaled_for = 0;
            // A picture that moves — an animated PNG or GIF, which is what an
            // animated Firefox theme is made of: `picture` is its canvas as it
            // stands, and the next frame is due at this time on the shell's
            // clock — below zero until the clock has first been read for it,
            // which is not when the theme is loaded: a harness gives the
            // shell its clock after it has made the shell. Null for a picture
            // that stays still.
            std::unique_ptr<AnimatedImage> animation;
            double next_frame_at = -1;
        };
        std::vector<Layer> layers;
        std::optional<Bitmap> laid;
        float laid_scale = 0;
    };
    ThemeLayers frame_pictures;
    ThemeLayers toolbar_pictures;
    ThemeLayers tab_background_pictures;
    std::vector<std::string> theme_problems;
    // Whether this window is the one in front: a theme may give the frame
    // of one that is not a color of its own.
    bool window_active = true;
    // The caret's blink (set_caret_blinks): when the reader last pressed a
    // key or a button, from which a caret shows steady and then blinks,
    // and which phase the last picture drew.
    bool caret_blinks = false;
    std::optional<double> caret_rest_from; // on script_now()'s clock
    std::optional<platform::CaretBlink> caret_blink_fixed;
    // The window's is the SpellService, which pages reach through the door:
    // it is changed under stores_mutex. A page's own asks that one.
    std::shared_ptr<Spelling> spell;
    std::uint64_t spell_seen = 0; // the dictionary (Spelling::version) the texts were last checked with
    std::uint64_t spell_services = 0; // the window's: how many it has been given
    news::SpellingIs spelling_told; // the window's: what the pages know
    news::SpellingIs spelling_now() const;
    void tell_spelling();
    void hear_spelling(news::SpellingIs const& told);
    std::optional<platform::CaretBlink> caret_blink_now() const
    {
        return caret_blink_fixed ? caret_blink_fixed : platform::caret_blink();
    }
    bool caret_drawn_shown = true;
    // The toolbar button the left button went down on and is still held
    // over: a theme may color a button that is held apart from one that is
    // pointed at.
    Hover pressed = Hover::None;
    float scale = 1; // device px per CSS px; the window's sizes and coordinates are device px
    // The zoom the reader has each site at, in percent, by zoom_key; a site
    // not named is at the level every site begins at. A count that moves
    // with every change, for whoever keeps them (the profile, the engines).
    std::map<std::string, int> zoom_levels;
    std::uint64_t zoom_changes = 0;
    int default_zoom = 100;
    int zoom_travel = 0; // a touchpad's travel with Ctrl held, not yet a step
    std::string downloads_directory;
    // The reader's own themes (the profile's themes folder): where a theme
    // of another browser's, downloaded, is converted into. Empty: none is.
    std::string user_themes_directory;
    // Sashfold's own wallpapers for the new-tab page: the folder of
    // pictures that ships with it. Empty: there are none to show.
    std::string wallpapers_directory;
    // Where about:themes reads Firefox's themes from: the add-ons site's
    // public search endpoint (a script's harness names a file instead).
    std::string theme_gallery_api = "https://addons.mozilla.org/api/v5/addons/search/";
    // Set by a download that turned out to be a theme and was put on: the
    // page the reader was on stays, and nothing was saved.
    bool theme_adopted = false;
    // A download turned out to be an extension's package: the offer made of
    // it, which the tab is sent to the add-ons page to show.
    std::uint64_t extension_offered = 0;
    // What the themes page says at its top the next time it is drawn: the
    // theme just put on from it.
    std::string themes_notice;
    int width;
    int height;
    std::vector<Tab> tabs;
    std::size_t active = 0;
    std::vector<Pending> pending;
    std::vector<PendingWindow> pending_windows;
    // The documents whose window.close() closes their tab, on the next tick.
    std::vector<dom::Document const*> pending_closes;
    // The ceiling on each page's script heap, in bytes; 0 is none. A page
    // opened from now on has it (Browser::set_js_heap_limit).
    std::size_t js_heap_limit = 0;
    // The release the update check was told of, when it is later than this
    // build, and whether the check is on (Browser::set_update_notice): what
    // the main menu's first row and about:sashfold say.
    std::string newer_version;
    bool update_checks = false;
    bool update_waits = false; // that release is fetched, checked, and installs at the next start
    bool update_installs = false; // this build replaces itself with a newer release
    // Notifications (the section before the chrome's geometry). The
    // desktop's notifier, the shell's alone; what the reader has said of
    // each site, the shell's to keep and each page's copy to read, with
    // whether the notifier has answered; the notices showing, by the
    // notifier's names for them; and a page's own names for the ones it
    // has asked for.
    platform::Notifier* notifier = nullptr;
    // What brings the window to the front, given the desktop's token
    // (Browser::set_on_raise_window).
    std::function<void(std::string const&)> raise_window;
    // The desktop's file chooser (the shell's), and the one open for a
    // page's file input: its tab and the input, which the page checks is
    // still there when the answer comes.
    Browser::FileChooserFactory file_chooser;
    struct OpenChooser {
        std::uint64_t tab = 0; // by its number (tab_id): others may close meanwhile
        asks::ChooseFiles::For what = asks::ChooseFiles::For::Input;
        std::uint64_t number = 0; // the page's, of its ask (files_asked)
        std::unique_ptr<platform::FileChooser> chooser;
        platform::FileChoice choice;
        std::uint64_t download = 0; // the download whose place is being asked for; 0: none is
    };
    std::optional<OpenChooser> open_chooser;
    // A page's: the inputs it has asked files for, by the number of the ask,
    // with the document its tab showed then.
    struct FilesAsked {
        dom::Element const* control = nullptr;
        std::string document;
    };
    std::map<std::uint64_t, FilesAsked> files_asked;
    std::uint64_t last_files_asked = 0;
    // And its questions for a camera, a microphone or a screen that are out.
    std::map<std::uint64_t, CaptureQuestion> capture_asked;
    std::uint64_t last_capture_asked = 0;
    // The downloads whose place the reader is still to be asked for, where
    // their settings have each file's place asked: one chooser at a time.
    std::deque<std::uint64_t> saves_to_ask;
    // The chooser the window draws itself, where the desktop has none (it is
    // open_chooser's, while it is open); and the folder it was last left in,
    // where the next one opens.
    BuiltinChooser* builtin_chooser = nullptr;
    std::string builtin_chooser_folder;
    // The folder the reader last chose to save a file in: the next save
    // chooser begins there.
    std::string last_save_folder;
    std::unique_ptr<BuiltinChooser> make_builtin_chooser(platform::FileChoice choice);
    ChooserLook chooser_look() const;
    // Web Authentication (ui/SecurityKeys.h, ui/KeySheet.h): the requests of
    // every tab, kept by the shell that keeps the chrome (an engine's page
    // reaches its shell's), and the sheet drawn for the tab in front; the
    // generation of the requests last drawn.
    std::shared_ptr<SecurityKeyRequests> security_keys = std::make_shared<SecurityKeyRequests>();
    KeySheet key_sheet;
    std::uint64_t key_sheet_seen = 0;
    // Whose requests are a tab's: its engine, or its document where pages
    // are not in engines (compared, never read).
    static void const* key_owner(Tab const& tab)
    {
        return tab.engine ? static_cast<void const*>(tab.engine.get()) : static_cast<void const*>(tab.document.get());
    }
    // The sheet of the tab in front, brought up to date; false with none.
    bool front_key_sheet();
    // What pages ask with alert() and its like (ui/PageDialogs.h), kept by
    // the shell that keeps the chrome, and the sheet drawn for the tab in
    // front.
    std::shared_ptr<PageDialogs> dialogs = std::make_shared<PageDialogs>();
    DialogSheet dialog_sheet;
    std::uint64_t dialogs_seen = 0;
    // A tab as a fetch made for it names it (net::RequestOwner::tab).
    static std::int64_t question_tab(Tab const& tab) { return tab.side || tab.id == 0 ? std::int64_t { -1 } : static_cast<std::int64_t>(tab.id); }
    // Asks the reader to sign in, for the loader: on the thread of a fetch.
    // `waits`: the pages have threads, and the window's own (this one) is the
    // only one that may not wait for what it would have to show itself.
    void ask_for_sign_ins(bool waits);
    bool front_dialog();
    void act_on_dialog(DialogSheetAction const& action);
    void hear_dialogs();
    // On the page's own thread: its question put to the reader. A page that
    // is shown in no tab has no place for one, and one that shares its
    // thread with the window cannot wait for an answer: it has the one a
    // script planned, or none.
    bindings::HostHooks::DialogAnswer ask_reader(Tab& tab, net::Url const& url, bindings::HostHooks::DialogKind kind,
        std::string const& message, std::string const& text);
    // The page in the tab is about to go for another: whether it may, asked
    // of the page and, where it says so, of the reader (beforeunload).
    static bool may_leave_page(Tab& tab, bool reload) { return !tab.realm || tab.realm->may_leave(reload); }

    KeySheetLook key_sheet_look() const;
    // What the reader did on the sheet, told to the requests.
    void act_on_key_sheet(KeySheetAction const& action);
    // A request's sheet changed on a ceremony's thread: drawn again. The
    // key settings likewise; they end when a page's request comes, which
    // needs the keys.
    bool hear_security_keys();
    // The window's key settings (ui/KeySettings.h), opened from the main
    // menu; laid out under the toolbar at the menu button's edge.
    KeySettings key_settings;
    bool key_settings_up();
    std::map<std::string, bool> notification_sites;
    bool notifications_available = false;
    std::function<void()> on_notification_sites_changed;
    struct ShownNotice {
        std::weak_ptr<Engine> engine; // whose page asked, where pages are in engines
        dom::Document const* document = nullptr; // and where they are not (compared, never read)
        std::uint64_t page_id = 0;
        std::string site;
        std::string tag;
        // One an extension shows (the notifications API) has no page: the
        // extension, the name it gave the notice, and the notice as it was
        // last shown, which an update changes in part.
        std::string extension;
        std::string name;
        platform::Notice last;
    };
    std::map<std::uint64_t, ShownNotice> shown_notices;
    std::uint64_t notice_ids = 0;
    // A notice whose picture is on its way, fetched and decoded on the
    // loader's threads; shown when it has come or failed, then without one.
    struct PictureComing {
        std::mutex mutex;
        bool done = false; // under the mutex
        std::shared_ptr<Bitmap const> picture; // under the mutex
    };
    struct WaitingNotice {
        ShownNotice who; // whose it is, as a shown one is told apart
        bindings::NotificationRequest request;
        std::shared_ptr<PictureComing> coming;
    };
    std::vector<WaitingNotice> waiting_notices;
    // Where the pages' workers run, when not on this thread
    // (Browser::set_worker_threads).
    bindings::WorkerThreads* worker_threads = nullptr;
    // The tabs closed last, the newest at the back, as many as the browsers
    // keep: Ctrl+Shift+T brings the newest back.
    static constexpr std::size_t closed_tabs_kept = 25;
    std::vector<ClosedTab> closed_tabs;
    // The tabs the tab in front has opened since it came to the front: each
    // goes after the last, so that three links opened from one page stand
    // beside it in the order they were opened.
    std::size_t opened_beside = 0;
    // The containers the shell offers, in order (see Browser::Container).
    std::vector<Browser::Container> containers;
    // Every page's localStorage, an area per container and origin (the
    // key is the container's name, a newline, the origin), kept for as
    // long as the shell runs and handed to each realm at that origin;
    // node-based, so a realm's pointer into it holds.
    std::map<std::string, bindings::StorageArea> storage;
    // What pages have done to them that other pages are still to hear of
    // (under stores_mutex): by which engine, 0 for the reader, and to which.
    struct AreaNews {
        std::uint64_t from = 0;
        std::string key;
        news::AreaChanged change;
    };
    std::vector<AreaNews> area_news;
    // Themes made of what sites sent their pages, to be offered and put on
    // (under stores_mutex too).
    std::vector<Browser::ThemePreset> themes_come;
    std::uint64_t engines_made = 0;
    // In a page's engine: its copies of the areas of the origins it has
    // shown, and the numbers of the changes it made itself, by key. What
    // another page did before one of them is not put over it.
    struct AreaCopy {
        bindings::StorageArea area;
        std::uint64_t opened_at = 0;
        std::uint64_t own_clear = 0;
        std::map<std::string, std::uint64_t> own;
    };
    std::map<std::string, std::unique_ptr<AreaCopy>> area_copies;
    // Every page's IndexedDB storage, one per container and origin (keyed
    // as `storage` is), and the folder their files go under, if any.
    std::map<std::string, std::shared_ptr<idb::Storage>> indexed_db;
    std::map<std::string, std::shared_ptr<fs::KeptStorage>> file_storages; // and the files its scripts keep
    std::string storage_directory;
    // When each localStorage area last changed, as far as the shell has
    // seen (note_storage_times): its count of changes as last looked at,
    // and the moment it was found to have moved. Keyed as `storage` is.
    struct StorageStamp {
        std::uint64_t seen = 0;
        std::int64_t modified = 0;
    };
    mutable std::map<std::string, StorageStamp> storage_stamps;

    std::string address;
    bool address_focus = false;
    // A toolbar button the keyboard is on: Tab past the page's last stop
    // comes to the toolbar — its buttons and the address bar in the order
    // they stand — and past its last back into the page, Shift+Tab the
    // other way (ChromeStop: the toolbar's order).
    enum class ChromeStop { Back, Forward, Reload, Home, Address, Star, Reader, Menu };
    // Whether the toolbar has a Home button: the reader's setting, kept
    // here so that laying the chrome out asks no store.
    bool home_button_shown = false;
    // A private tab has been opened and the private tabs' session has not
    // been ended since (end_private_session_if_over).
    bool private_session = false;
    // What use_page_looks last told the font manager, and whether what
    // moves by itself in the window — a wheel's glide, a theme's pictures —
    // is kept still because the reader, or their desktop, asks for less
    // motion.
    std::array<std::string, 3> generic_families_set;
    bool motion_reduced = false;
    // Ctrl+Tab by recent use (cycle_tabs_by_use): the count a tab is
    // stamped from when it comes to the front, and, while a round is under
    // way, the tabs in the order it goes through them and where it is.
    std::uint64_t seen_count = 0;
    std::vector<std::size_t> tab_cycle;
    std::size_t tab_cycle_at = 0;
    std::optional<ChromeStop> chrome_focus;
    // The address bar's selection, in bytes of `address`: from the anchor
    // to the caret, either way round; the two are one place when nothing is
    // selected. What the field held before each edit, for Ctrl+Z, and what
    // Ctrl+Z took back, for Ctrl+Y. And a press on the field that is being
    // held: the pointer's moves extend the selection from where it began.
    std::size_t caret = 0;
    std::size_t address_anchor = 0;
    struct AddressState {
        std::string text;
        std::size_t caret = 0;
        std::size_t anchor = 0;
    };
    std::vector<AddressState> address_undone;
    std::vector<AddressState> address_redone;
    bool address_typing = false; // the last edit was a letter typed: the next one joins it as one step back
    bool address_dragging = false;
    double address_pressed_at = -1e9;
    int address_pressed_x = 0;
    int address_presses = 0;
    // What the address bar offers for what is being typed in it: the rows
    // of the list under it, the first what Enter does. `address_typed` is
    // what the reader wrote, kept while a completion or a chosen row stands
    // in the field in its place.
    struct Suggestion {
        enum class Kind { Go, Search, Tab, Bookmark, History, Extension } kind = Kind::Go;
        std::string url; // where it leads; a search's own address; what an extension is told
        std::string title; // what the row says first
        std::string detail; // and after it, dimmer
        std::size_t tab = 0; // Tab: which one
        bool deletable = false; // Extension: it is told when the row is taken away
    };
    std::vector<Suggestion> suggestions;
    std::size_t suggestion_chosen = 0;
    bool suggesting = false;
    std::string address_typed;
    // The extension the address bar is for just now, its keyword having
    // been typed there, and what it offers (BrowserOmnibox.cpp).
    struct KeywordRow {
        std::string content; // what it is told when the row is taken
        std::string description;
        bool deletable = false;
    };
    struct KeywordUse {
        std::string extension; // empty: the bar is nobody's
        std::string keyword; // as the reader wrote it
        std::string typed; // what it was last told of
        std::uint64_t asked = 0; // by which number
        std::vector<KeywordRow> rows;
    };
    KeywordUse keyword_use;
    std::uint64_t keyword_questions = 0;
    std::map<std::string, std::string> keyword_defaults; // extension → its words for the first row
    std::set<std::string> preconnected; // the hosts a completion has opened a connection to
    bool preconnects = true; // off for a script, which reaches for no network of its own accord
    // What the reader has set (ui/Settings.h): one store, the shell's and
    // every page's, kept in the profile's settings.json. `settings_taken`
    // is the count of its changes the shell has acted on.
    std::shared_ptr<SettingsStore> settings_store = std::make_shared<SettingsStore>();
    // What the reader keeps on the new-tab page (ui/NewTabStore.h): one for
    // the window and every page's engine.
    std::shared_ptr<NewTabStore> new_tab_store = std::make_shared<NewTabStore>();
    // Its weather (ui/Weather.h), shared likewise, and the folder of the
    // pictures for it that ships with Sashfold.
    std::shared_ptr<WeatherDesk> weather_desk = std::make_shared<WeatherDesk>();
    std::string weather_directory;
    std::uint64_t settings_taken = 0;
    Settings settings() const { return settings_store->get(); }
    // What a web page goes by of them: in an engine as the window last told
    // it, elsewhere as they are. And what the window has told its pages.
    news::PageSettings page_settings;
    static news::PageSettings page_settings_of(Settings const& now)
    {
        return { now.open_pdfs, now.downloads_status_bar, now.open_tabs_in_front, now.https_only, now.keep_certificate_exceptions };
    }
    news::PageSettings settings_for_page() const { return engine_self ? page_settings : page_settings_of(settings()); }
    // Where downloads go when the reader has named no folder: the desktop's.
    std::string downloads_default;
    // What the settings page says at its top the next time it is drawn.
    std::string settings_notice;
    // Why the new-tab page's cog could not take the last choice: said in
    // its panel until another choice is made or the panel is closed. (The
    // page is drawn anew each time it is shown, from its address alone.)
    std::string new_tab_notice;
    bool settings_problem = false;
    // The profile's folder, for the settings page to name and show.
    std::string profile_folder;
    // The filter lists read, each with how many rules it holds, and where
    // from: what the settings page says of content blocking.
    std::vector<std::pair<std::string, std::size_t>> filter_lists;
    std::string filter_folder;
    // The update check was turned off for this run, whatever is set.
    bool updates_available = true;
    // The languages the system is set to, as tags: what pages are asked
    // for while the reader has named none.
    std::vector<std::string> system_languages { "en-US", "en" };
    // The proxy settings of the system itself, as the host read them: what
    // "use the system's" in the reader's settings stands for. Direct until
    // the host says (a test, a scripted run and a render are never told).
    net::ProxyConfig system_proxy;
    // Settings that stand in place of the reader's while they are set: the
    // ones the browser was started with (--proxy).
    std::optional<net::ProxyConfig> proxy_override;
    // What a page's own shell has of both: words for the settings page.
    ProxyWords proxy_words;
    // Which extension's proxy settings were in force when last looked, and
    // what they were: what the extensions that listen are told a change of.
    std::string proxy_control_seen;
    // An input method's composing text in the shell's own fields (a
    // control's lives in its tab's ControlStates), and which field it is in.
    std::string preedit;
    enum class PreeditOwner { None, Address, Find } preedit_owner = PreeditOwner::None;

    int mouse_x = -1;
    int mouse_y = -1;
    // The pointer as the page last heard of it (pointer_moved): where, so
    // that a page changing under a still pointer gets the boundary events
    // and not a move; and the realm that heard the press, which hears the
    // release when the pointer has left the page.
    int pointer_sent_x = -1;
    int pointer_sent_y = -1;
    bindings::Realm* pointer_realm = nullptr;
    bindings::Realm* pressed_realm = nullptr;
    // Where that press was, in the window and in the realm's client
    // coordinates: a drag that leaves the document is measured from it.
    int pressed_at_x = 0;
    int pressed_at_y = 0;
    std::pair<int, int> pressed_client;
    bindings::MouseInit drag_point(Tab const& tab, int x, int y) const;
    dom::Element const* pointer_traced = nullptr; // the last element the pointer trace named
    platform::Modifiers press_modifiers;
    Hover hover = Hover::None;
    std::size_t hover_index = 0;
    std::size_t hover_level = 0; // which of the open menus, for Hover::MenuRow
    std::optional<net::Url> hover_link;
    dom::Element const* hover_link_frame = nullptr; // the frame the link under the pointer is in, when it is in one
    std::string hover_link_target; // that link's target attribute
    // Until when the reader's last click or key counts as a gesture a page
    // may open a window on.
    std::chrono::steady_clock::time_point activation_until {};
    bool selecting = false; // the left button went down on page text and is still held
    bool editing_drag = false; // ... in an editing host: the drag selects in the document too
    // Drag and drop (HTML §6.11.5): a press on what can be dragged, which
    // becomes a drag once the pointer moves far enough with the button
    // held, and the drag under way.
    struct DragCandidate {
        bindings::Realm* realm = nullptr;
        dom::Element* source = nullptr;
        std::string kind; // "selection", "link", "element"
        std::vector<std::pair<std::string, std::string>> data;
        std::string label;
        int x = 0;
        int y = 0;
        bindings::MouseInit init;
        std::optional<bindings::Realm::SelectionPoints> dragged;
        // A field's selected text dragged: the field and the part of its value.
        dom::Element const* field = nullptr;
        std::pair<std::size_t, std::size_t> field_range;
    };
    std::optional<DragCandidate> drag_candidate;
    // The last press in a text field (to count a double or triple press),
    // and the selection a held press is making there: the unit it began on
    // ([start, end), what a word or line press took) and the end held still.
    struct FieldPress {
        dom::Element const* control = nullptr;
        std::chrono::steady_clock::time_point at;
        int x = 0;
        int y = 0;
        int count = 1;
    };
    std::optional<FieldPress> field_press;
    // The last press on a page's text, to count a double or triple press.
    struct PagePress {
        std::chrono::steady_clock::time_point at;
        int x = 0;
        int y = 0;
        int count = 1;
    };
    std::optional<PagePress> page_press;
    struct FieldDrag {
        dom::Element const* control = nullptr;
        std::size_t start = 0;
        std::size_t end = 0;
        int count = 1;
        std::size_t anchor = 0;
    };
    std::optional<FieldDrag> field_drag;
    struct DragOperation {
        bindings::Realm* realm = nullptr;
        dom::Element* immediate = nullptr;
        dom::Element* current = nullptr;
        std::string operation = "none";
        std::string label;
        std::optional<bindings::Realm::SelectionPoints> dragged;
        bool from_selection = false;
        dom::Element* drop_host = nullptr;
        std::optional<std::pair<dom::Node*, std::uint32_t>> drop_point;
        bindings::MouseInit init;
        // The text field a drop would go into, and where in its value; the
        // field the drag came from, and the part of its value.
        dom::Element const* drop_field = nullptr;
        std::size_t drop_index = 0;
        dom::Element const* field = nullptr;
        std::pair<std::size_t, std::size_t> field_range;
        // A drag from another program: no source here; the files it carries,
        // and a file input a drop would give them to.
        bool external = false;
        std::vector<dom::forms::ChosenFile> files;
        dom::Element const* drop_file_input = nullptr;
    };
    std::optional<DragOperation> drag_op;
    // A page's drag handed to the desktop when it left the window: the
    // source's side, kept for its dragend (and, when the drop moved the text,
    // for taking it out of its place).
    struct OutDrag {
        bindings::Realm* realm = nullptr;
        bindings::MouseInit init;
        dom::Element const* field = nullptr;
        std::pair<std::size_t, std::size_t> field_range;
        std::optional<bindings::Realm::SelectionPoints> dragged;
        bool from_selection = false;
    };
    std::optional<OutDrag> out_drag;
    // The shell's: how to hand a drag to the window, and whether one is out
    // there now (a drag of ours over our own window is not taken back in).
    Browser::DragOutStarter drag_out_starter;
    bool drag_out_open = false;
    // The shell's side of a drag from another program: how to read what it
    // carries and how to tell its window what a drop would do, and the
    // formats it offers under the names pages know them by.
    struct OsDrag {
        Browser::DragReader read;
        Browser::DragAnswer answer;
        std::vector<std::pair<std::string, std::string>> formats; // page's name, the offer's
        std::vector<dom::forms::ChosenFile> files;
        std::string answered;
        // The address it carries, when it carries one and no files, read as
        // it came over the window: what the bookmarks bar would take.
        std::vector<std::pair<std::string, std::string>> link;
    };
    std::optional<OsDrag> os_drag;
    // The scrollbar thumb the left button took hold of, and where along it.
    struct BarDrag {
        dom::Element const* box = nullptr;
        bool vertical = true;
        float grab = 0;
    };
    std::optional<BarDrag> bar_drag;
    // What the pointer carries of the bookmarks: one of the reader's own
    // pressed on the bar or in a bookmarks menu and moved with the button
    // held, or a page taken by its tab, by the mark at the head of its
    // address or by a link to it; and where it would be put if it were let
    // go now.
    struct BookmarkCarry {
        std::uint64_t id = 0; // one of the reader's own, moved or copied; 0: a bookmark is made where this lands
        std::string title; // of the bookmark made, with its address
        std::string url;
        int press_x = 0;
        int press_y = 0;
        enum class From : std::uint8_t { Bar, Menu, Tab, Address, Page };
        From from = From::Bar;
        std::size_t menu_level = 0; // From::Menu: the row pressed, chosen if the button comes up on it unmoved
        std::size_t menu_row = 0;
        bool opens_in_tab = false; // Ctrl was held at the press: let go unmoved, the bookmark opens in a tab of its own
        bool folder_button = false; // a folder of the bar, whose menu the press opened
        bool under_way = false; // moved far enough to be a carrying and not a click
        bool copies = false; // Ctrl was held at the press: a copy is put down and the original stays
        enum class Over : std::uint8_t { Nothing, Folder, Tab, TabStrip, Page };
        Over over = Over::Nothing;
        std::uint64_t folder = 0; // Over::Folder: the folder, and the place among its children
        std::size_t at = 0;
        bool into = false; // onto the folder itself, to its end, and not between two of its children
        Rect mark; // the line at that place, or the box of what it would go into
        std::size_t tab = 0; // Over::Tab
        int x = 0; // where the pointer is
        int y = 0;
        // The folder of the bar the pointer rests on (carry_overflow for the
        // chevrons) and since when: held there, its menu opens. And the one
        // whose menu is open for the carrying.
        std::uint64_t rests_on = 0;
        double rests_since = 0;
        std::uint64_t opened = 0;
    };
    std::optional<BookmarkCarry> carry;
    // What the page in front is dragging, as its engine said when the drag
    // began (a shell that keeps the chrome alone does not see the page's
    // drag itself): empty when none is under way.
    std::vector<std::pair<std::string, std::string>> page_drag_data;
    // A media element's timeline or volume held down and dragged.
    struct MediaDrag {
        dom::Element const* element = nullptr;
        layout::MediaControlsPart part = layout::MediaControlsPart::None;
    };
    std::optional<MediaDrag> media_drag;

    // The find bar: shared by the tabs, its matches kept per tab.
    bool find_open = false;
    bool find_focus = false;
    // The answer of the question bar the keyboard is on (0 Allow, 1 Block,
    // 2 the close button), while it is: Alt+Shift+A takes it there.
    std::optional<int> question_focus;
    std::string find_query;
    std::size_t find_caret = 0; // bytes into find_query
    bool find_select_all = false;

    // Keyboard link-hints: a label on every visible link while they show.
    struct Hint {
        std::string label;
        net::Url url;
        float x = 0; // page coordinates of the link's first run
        float y = 0;
    };
    bool hints_active = false;
    std::string hint_typed;
    std::vector<Hint> hints;

    bool devtools_open = false; // the panel under the content: DOM tree, box and style

    // The command palette: the commands it offers, built when it opens;
    // which of them the query's words match, in order; and the one
    // highlighted among those.
    struct Command {
        std::string label;
        std::function<void()> run;
    };
    bool palette_open = false;
    // A theme's picture moved on a frame and nothing else changed: the
    // header is painted again, the page is not (advance_theme_pictures).
    bool header_dirty = false;
    // The tabs whose pages were loading when the strip was last drawn, and
    // the step its rings stood at (loading_signature).
    std::string loading_drawn;
    // Whether any of the window can be seen (Browser::set_window_visible).
    bool window_visible = true;
    // The reader's bookmarks, what the page about them says at its top the
    // next time it is drawn, and what is kept of them between layouts: how
    // wide each of the bar's is, and their icons decoded.
    Bookmarks bookmarks;
    std::string bookmarks_notice;
    // Where the dated copies of them are kept, and the home folder other
    // browsers' bookmarks are looked for under: both empty until the window
    // says, and then nothing is kept, nothing looked for.
    std::string bookmark_backups_directory;
    std::string bookmark_sources_home;
    mutable std::vector<int> bookmark_widths_kept;
    mutable std::uint64_t bookmark_widths_at = ~std::uint64_t { 0 };
    mutable float bookmark_widths_scale = 0;
    mutable std::unordered_map<std::uint64_t, std::shared_ptr<Bitmap const>> bookmark_icons;
    mutable std::uint64_t bookmark_icons_at = ~std::uint64_t { 0 };
    std::string palette_query;
    std::size_t palette_caret = 0; // bytes into palette_query
    bool palette_select_all = false;
    std::vector<Command> palette_commands;
    std::vector<std::size_t> palette_matches; // indices into palette_commands
    std::size_t palette_index = 0; // into palette_matches
    static constexpr std::size_t palette_rows_shown = 8;
    std::vector<Browser::ThemePreset> theme_presets;
    std::optional<std::string> theme_request; // a preset's file the reader chose, until the host takes it
    // The file of the theme that is on, and of the one a build ships: what
    // the settings name by a file, or by none.
    std::string theme_file_now;
    std::string shipped_theme_file;
    // Counts the changes to the containers, for whoever keeps them.
    std::uint64_t containers_changes = 0;
    // The least number a new container is given: one past the greatest
    // any container here ever had, so that none is used twice.
    std::uint32_t containers_next = 1;
    // The containers taken away since the host last asked: their cookies go.
    std::vector<std::string> containers_removed;

    // Menus: the one a right click, the Menu key or the toolbar's button
    // opened, and the submenus open from it, outermost first. An item
    // without a label is a separator; one with children opens them as a
    // submenu instead of running. What an item does is settled when its
    // menu is built, from values — a URL, a tab's index, a window point —
    // never from a pointer into a page, which may be gone by the choosing.
    struct MenuItem {
        std::string label;
        std::string shortcut; // shown at the row's right end, for the reader's memory only
        std::function<void()> run;
        bool enabled = true;
        bool checked = false;
        std::vector<MenuItem> children;
        // The row is one of the reader's bookmarks, folders or separators:
        // which, so that it can be picked up and carried from the menu and
        // something carried can be put down beside it.
        std::uint64_t bookmark = 0;

        // The label over a group of rows; a row under one stands in a little;
        // and a row that is no separator though it has nothing to say.
        bool heading = false;
        bool indented = false;
        bool blank = false;

        bool separator() const { return label.empty() && !blank; }
        bool choosable() const { return !separator() && !heading && enabled; }
    };
    struct MenuLevel {
        std::vector<MenuItem> items;
        // Where it hangs from: its top left corner at (x, y), or, for a
        // submenu, beside the row of its parent that opened it.
        int x = 0;
        int y = 0;
        bool right_aligned = false; // (x, y) is its top right corner instead
        std::optional<std::size_t> parent_row;
        std::optional<std::size_t> highlighted;
        // The bookmarks folder whose children the rows are, when the menu
        // is one's (the bar itself for the chevrons' menu).
        std::uint64_t bookmark_folder = 0;
        // The first row shown, in a menu too long for the window.
        std::size_t first_row = 0;
        // A select's list: at least as wide as the select, hung from its
        // bottom edge or, with more room there, standing on its top edge,
        // and no more than so many rows tall.
        int least_width = 0;
        int above = -1;
        std::size_t most_rows = 0;
    };
    std::vector<MenuLevel> menus;
    // The select whose list the open menu is; and what was typed at a list
    // a moment ago, which the next letter goes on from.
    dom::Element const* select_list = nullptr;
    // What a color well or a date's field has open to choose from, and the
    // value it last gave its control. It is a menu in every other way: it
    // holds the pointer and the keys, and a press off it closes it.
    struct OpenPicker {
        dom::Element const* control = nullptr;
        std::unique_ptr<ControlPicker> picker;
        std::string given;
        bool committed = true; // whether the page has had its change event
    };
    std::optional<OpenPicker> open_picker;
    // The downloads button's panel (ui/DownloadsPanel.h). Opened by the
    // reader it holds the keys, as a menu does; opened by itself, for a
    // download that began, it holds nothing and goes away after a while.
    std::unique_ptr<DownloadsPanel> downloads_panel;
    bool downloads_panel_taken = false; // the reader opened it, or pressed something in it
    bool downloads_panel_held = false; // the button went down in it
    double downloads_panel_until = 0; // when one that opened by itself goes away
    double downloads_panel_drawn_at = 0;
    bool panel_dirty = false; // it alone is drawn again
    Rect panel_painted; // where it was when it was last painted
    std::uint64_t downloads_panel_changes = 0; // the list as its rows show it
    std::uint64_t downloads_panel_progress = 0;
    std::uint64_t downloads_announced = 0; // the additions it has opened for
    std::uint64_t downloads_opened_at = 0; // the changes that files to open when done were looked for in
    std::set<std::uint64_t> open_when_done;
    // The status bar along the window's foot while files are on their way
    // (ui/DownloadBar.h draws what moves in it). It tells of every file that
    // was on its way since it came up, as one; once none is, it says how
    // that went and goes away after a while.
    struct DownloadsAtFoot {
        bool up = false;
        bool dirty = false; // it alone is drawn again
        bool words_dirty = false; // and more of it than the tube
        int percent = 0; // as last told
        std::set<std::uint64_t> files;
        DownloadBar bar;
        DownloadBar::State state;
        std::string words;
        std::uint64_t changes = 0; // the list as the words tell of it
        std::uint64_t progress = 0;
        double told_at = 0;
        double arrived_at = 0; // when something last arrived
        double until = 0; // when it goes, once nothing is on its way
        std::uint64_t pictures_drawn = 0; // DownloadBarPictures::turns
    };
    DownloadsAtFoot at_foot;
    // What the bars are drawn from, made from the setting, the theme and the
    // reader's own files: on a thread of its own where there are files to
    // read, and until that is done the bars keep what they had.
    std::shared_ptr<DownloadBarKit> bar_kit;
    std::future<std::shared_ptr<DownloadBarKit>> bar_kit_coming;
    bool bar_kit_again = false; // something changed while one was on its way
    std::uint64_t panel_pictures_drawn = 0;
    // The status bar shown with nothing on its way, for about:download-bars.
    std::optional<DownloadBarPreview> bar_preview;
    double bar_preview_from = -1;
    std::set<std::uint64_t> bar_preview_over; // the files the bar was of when it began
    bool downloads_status_bar = true; // as the settings have them
    std::string download_animation = "theme";
    bool menus_open() const { return !menus.empty() || open_picker.has_value() || (downloads_panel && downloads_panel_taken); }
    std::u32string typed_ahead;
    double typed_ahead_at = 0;
    bool main_menu_open = false; // the open menu is the toolbar button's, which stays lit
    bool site_menu_open = false; // or the one under the address bar's dot
    // The button whose press opened the menu, until it comes up: held down
    // and let go over an item, it chooses that item.
    int menu_press_button = 0;
    int menu_press_x = 0; // where the pointer was when that button went down
    int menu_press_y = 0;

    // The clock the pages' timers run on (ms); wall time unless the replay
    // installs a virtual one. And when the current entry into script began,
    // for the slow-script stop.
    std::function<double()> clock;
    std::chrono::steady_clock::time_point script_started = std::chrono::steady_clock::now();
    // The local time the new-tab page opens on; the OS's unless the replay
    // fixes one. And how many new-tab pages have been made, for which of
    // the theme's pictures the next one opens on.
    std::function<WallTime()> wall_clock;
    std::atomic<std::size_t> new_tabs_opened { 0 };
    // The wallpaper the last new tab took at random (its address, folded
    // to a number): the next one takes another where there is another.
    std::atomic<std::uint64_t> wallpaper_last { 0 };
    // The time in the world, in seconds since the epoch, and what a moment
    // of it is on the reader's calendar and clock: the system's unless set.
    std::function<std::int64_t()> unix_clock;
    std::function<WallTime(std::int64_t)> local_clock;
    std::int64_t unix_now() const;
    WallTime local_time(std::int64_t moment) const { return local_clock ? local_clock(moment) : local_of(moment); }
    // The reader's history (ui/History.h): one for the window and every
    // page's engine, each of which notes its own visits.
    std::shared_ptr<History> history_store = std::make_shared<History>();
    // What the reader has said of single sites (ui/SiteRules.h): one store,
    // the shell's and every page's.
    std::shared_ptr<SiteRules> site_rules = std::make_shared<SiteRules>();
    // The cameras and microphones, and whether some have come or gone. A
    // page's are the ones it asks for through its connection
    // (Engine::capture).
    std::shared_ptr<platform::CaptureDevices> capture_devices;
    std::unique_ptr<capture::Asking> capture_asking; // in an engine's page
    std::shared_ptr<std::atomic<bool>> capture_moved = std::make_shared<std::atomic<bool>>(false);
    std::unique_ptr<platform::CaptureWatch> capture_watch;
    // The reader's extensions (ext/Store.h): one list for the window and
    // every page's engine, which the add-ons page reads and changes.
    std::shared_ptr<ext::Store> extensions = std::make_shared<ext::Store>();
    std::string history_notice; // what the history page says once of what was just done
    // What the reader has downloaded (ui/DownloadList.h): one list for the
    // window and every page's engine. How many it had been given when the
    // reader last looked at it: the toolbar's button wears the accent while
    // it has been given more. What hands a file to the desktop to be opened
    // or shown in its folder (platform/OpenFile.h; a script's records what
    // was asked). And a download that has just been taken, as a theme is:
    // the tab stays on the page it shows.
    std::shared_ptr<DownloadList> download_list = std::make_shared<DownloadList>();
    // What does the downloading (ui/DownloadManager.h): the window's, which
    // every page's engine shares. The download the downloads page last
    // asked for, whose end it says once; and when the list's open pages
    // were last drawn for the bytes that had arrived.
    std::shared_ptr<DownloadManager> download_manager = std::make_shared<DownloadManager>(download_list);
    int downloads_at_once = 0; // as the manager was last told, which begins as the settings do
    int download_retries = 3;
    std::uint64_t download_asked = 0;
    std::uint64_t downloads_progress_refreshed = 0;
    std::chrono::steady_clock::time_point downloads_progress_at {};
    // What the downloads page said last, and when: a list that draws itself
    // again a moment later, for what the download did next, says it still.
    std::string downloads_said;
    std::chrono::steady_clock::time_point downloads_said_at {};
    // How long the list in front waits before it is drawn again for bytes
    // that have arrived, in milliseconds: one setting for the window and
    // its pages' engines (a script has it drawn at once).
    static inline std::atomic<int> downloads_refresh_ms { 900 };
    std::uint64_t downloads_seen = 0;
    std::uint64_t downloads_refreshed = 0; // the list's changes when its open pages were last looked over
    std::uint64_t settings_refreshed = 0; // the same, for the settings and their page
    // How the new-tab page is set (its settings' values, one after another),
    // as the open new-tab pages were last told of it.
    std::string new_tab_look;
    // The tab whose new-tab page is being made at this moment: a change it
    // makes to the settings on the way is in the page it is making.
    Tab const* new_tab_drawing = nullptr;
    bool settings_drawing = false; // a settings page is being drawn, with what its address asked being done
    std::string settings_said; // what the settings page last said at its top, and when
    bool settings_said_problem = false;
    std::chrono::steady_clock::time_point settings_said_at;
    std::string downloads_notice; // what the downloads page says once of a file that has just arrived
    std::function<void(std::string const& path, platform::OpenAs how, std::function<void(bool taken)> done)> file_opener;
    std::shared_ptr<DesktopAnswers> desktop_answers = std::make_shared<DesktopAnswers>();
    bool download_taken = false;

    Bitmap frame;
    // The frame as layers (Browser::frame_plan): whether it is asked for;
    // the plan last made; `frame` as a layer — a pointer to it that owns
    // nothing, its version, and what of it was painted since the plan
    // before; and the plan put together in software for frame().
    bool layered = false;
    gpu::FramePlan plan;
    std::shared_ptr<Bitmap const> frame_layer;
    std::uint64_t frame_version = 1;
    Rect frame_changed;
    bool frame_changed_whole = true;
    gpu::KeepingCompositor plan_compositor;
    Bitmap plan_frame { 1, 1 };
    bool making_plan = false;
    // An engine's page: the shell it is a tab of draws the page's pictures
    // as layers, so what this page paints over its bands is kept apart
    // from them (ScrollPicture::over, ::thumb).
    bool in_layers = false;
    std::shared_ptr<Bitmap const> thumb_picture;
    Color thumb_picture_color;
    // The shell: whether the picture to scroll was said with the page's
    // picture as it is shown, and so shows what that shows.
    bool scroll_current = false;
    // Whether the shell's frame has the page's place open, the page's
    // pictures being layers under it.
    bool page_in_layers() const { return layered && pages_in_engines && !engine_self; }
    void note_frame_painted(std::optional<Rect> part);
    // Whether the page is to be painted again, and the content generation:
    // every `dirty = true` moves it on, as something the page shows may
    // have changed; scrolled() asks for a paint without moving it, for a
    // change that moved the page and nothing in it (tall_bands).
    struct PaintDirt {
        bool value = true;
        std::uint64_t generation = 1;
        PaintDirt& operator=(bool painted_again)
        {
            if (painted_again)
                ++generation;
            value = painted_again;
            return *this;
        }
        // SASHFOLD_TRACE_DIRTY names the place each time a paint is asked
        // for, and what each paint was for (Browser::frame).
        static bool traced()
        {
            static bool const asked_for = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_DIRTY"); return asked && *asked && *asked != '0'; }();
            return asked_for;
        }
        static void trace(char const* what, std::source_location const& where)
        {
            if (traced())
                std::cerr << what << ": line " << where.line() << " (" << where.function_name() << ")\n";
        }
        // Something the page shows may have changed, here.
        void mark(std::source_location const where = std::source_location::current())
        {
            trace("dirty", where);
            ++generation;
            value = true;
        }
        operator bool() const { return value; }
        void scrolled(std::source_location const where = std::source_location::current())
        {
            trace("scrolled", where);
            value = true;
        }
        // A change the kept bands' signatures see for themselves (styles
        // and layout brought up to date): painted, without the generation
        // moving.
        void covered(std::source_location const where = std::source_location::current())
        {
            trace("covered", where);
            value = true;
        }
    };
    PaintDirt dirty;
    // Only video pictures changed since the frame was painted: painted
    // again where they are, and nothing else (paint_videos).
    bool video_dirty = false;
    // The document whose element is shown full screen, while one is: its
    // page has the whole window (layout_chrome).
    dom::Document const* fullscreen_document = nullptr;
    Profile profile; // the counts and the milliseconds, since the start

    // Adds what a scope took to one of the profile's sums when the scope
    // ends, and, when asked, leaves that one span's own length too.
    struct Stopwatch {
        double& sum;
        double* last;
        std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
        explicit Stopwatch(double& the_sum, double* the_last = nullptr)
            : sum(the_sum)
            , last(the_last)
        {
        }
        Stopwatch(Stopwatch const&) = delete;
        Stopwatch& operator=(Stopwatch const&) = delete;
        ~Stopwatch()
        {
            double const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            sum += ms;
            if (last)
                *last = ms;
        }
    };

    Impl(Loader& the_loader, Theme the_theme, int the_width, int the_height);

    // An engine's shell: the page of one tab of another shell, at the
    // display's scale, with nothing of the chrome. The tab comes as the
    // shell has it — its container, the history it was given — and is drawn
    // here when it is the blank page every new tab begins as.
    Impl(Loader& the_loader, Theme the_theme, int the_width, int the_height, Engine& the_engine, float the_scale,
        Tab the_tab, bool blank);

    // --- The engines -----------------------------------------------------------

    // The rectangle of the window an engine's page has: everything below
    // the chrome, the find bar included in the chrome.
    Rect page_rect() const { return layout_chrome().content; }

    // The engine a tab's page is in, made the first time it is asked for —
    // at the size and scale the page has now, holding the history the tab
    // came with (a session's, a closed tab's, a copied one's); null in a
    // shell that is whole.
    Engine* engine_of(Tab& tab);
    Engine const* engine_of(Tab const& tab) const { return pages_in_engines || tab.side ? tab.engine.get() : nullptr; }

    // The number a tab is known by to extensions.
    static std::uint64_t tab_id(Tab& tab);
    // Whose requests the loader is asked for while a tab's page asks
    // (net/RequestOwner.h): the tab's, or no tab's for a page shown in none.
    static net::RequestOwner owner_of(Tab& tab);
    // The number of the frame an element of the tab's page holds.
    static std::uint64_t frame_number(Tab& tab, dom::Element const& container);
    // The same owner with the frame that asks said, where a frame's realm
    // is the one asking (bindings::asking_frame).
    // For a document's requests, which end with it.
    std::shared_ptr<net::StopWhenGone> new_requests();
    net::RequestOwner with_asking_frame(net::RequestOwner owner, dom::Document* document);

    // --- Pages in no tab: the extensions' backgrounds ----------------------------
    // An extension that is on and has a background has it running from the
    // browser's start, or from its being installed or turned on, until it is
    // turned off or removed: a page of its own origin in an engine of its
    // own, shown nowhere. (Both stores now let a background sleep while
    // nothing wakes it; one that stays awake is what every extension was
    // written against first, and is still right.)
    struct SidePage {
        std::string extension;
        std::uint64_t revision = 0;
        std::unique_ptr<Tab> tab;
        bool panel = false; // the extension's popup, and not its background
        bool offscreen = false; // a document it asked for through the offscreen API
        bool dock = false; // its side panel, open beside the page in front
        std::uint64_t flow = 0; // a sign-in of its that needs no reader, tried where nothing is shown (AuthFlow)
        // Who is waiting to hear that an offscreen document has loaded: the
        // context that asked for it, and the reply it waits for.
        std::uint64_t asked_by = 0;
        std::uint64_t reply = 0;
        bool background() const { return !panel && !dock && !offscreen && flow == 0; }
    };
    std::vector<SidePage> side_pages;

    // --- Frames that are pages of their own (_plans/FRAME-PROCESS-DESIGN.md) ---
    // A frame whose document is another site's than its page's is a page of
    // its own, in its site's process: an engine like a tab's, with no place
    // in the strip, shown in the frame's place. `holder` is the engine whose
    // page the frame is in, `frame` that page's number for it, `top` the tab
    // (Tab::number of its engine at the time) it is all shown in.
    struct FramedPage {
        std::unique_ptr<Tab> tab;
        std::uint64_t holder = 0;
        std::uint64_t frame = 0;
        std::uint64_t within_tab = 0; // Tab::id
        bool loaded = false; // and the page that holds it was told
        std::shared_ptr<PagePicture const> shown; // its picture, as the window last took it
    };
    std::vector<FramedPage> framed_pages;
    // SASHFOLD_FRAME_PROCESSES=1, until it is the default.
    static bool frames_apart();
    std::uint64_t away_frames_made = 0; // in a page: the numbers it has given
    FramedPage* framed_page_of(Engine const* engine);
    FramedPage* framed_page_at(std::uint64_t holder, std::uint64_t frame);
    // The tab, the side page or the framed page an engine is the page of.
    Tab* tab_with(Engine const* engine);
    Tab* tab_with(std::uint64_t engine_number);
    void hear_frame_goes(std::shared_ptr<Engine> const& engine, asks::FrameGoes& asked);
    void hear_frame_deed(std::shared_ptr<Engine> const& engine, asks::DoToFrame& asked);
    void hear_frame_over(std::shared_ptr<Engine> const& engine, std::uint64_t frame);
    // What the framed pages said is heard; one that has loaded, or is lost,
    // is told of to the page that holds its frame.
    void hear_framed_pages();
    // The framed pages in an engine's page end with it, and those in theirs.
    void end_framed_pages_in(std::uint64_t holder);
    void stop_framed_page(FramedPage& page);
    // In a page: a frame of its went to a page of its own; what that page's
    // window did; that it loaded.
    void frame_went(Tab& tab, dom::Element const& container, std::uint64_t handed, std::vector<bindings::FrameAncestor> const& ancestors,
        std::shared_ptr<bindings::OpenerLink> link);
    void done_to_frame(news::DoneToFrame told);
    void frame_is(news::FrameIs const& told);
    // In a page that is in a frame: the links its realm is made with.
    void link_up_embedder(Tab& tab);
    // In a page: the marks of its frames that are pages of their own, as the
    // frames were last drawn; and what its painting leaves open, which is
    // those and its videos' pictures.
    void gather_away_marks(Tab& tab);
    void gather_shown_apart(Tab& tab);
    // In the window: the pictures of the pages in a tab's frames, as those
    // pages last said them; the layers that show them under the page's
    // picture, which is open there; and the same painted into a frame.
    void take_framed_pictures();
    void add_framed_layers(Tab const& holder, int x, int y, Rect const& clip, int depth = 0);
    void paint_framed(Bitmap& onto, Tab const& holder, int x, int y, Rect const& clip, int depth = 0);
    // The room each page in a frame has is the frame's, as its page says it.
    void tell_framed_rooms(Tab const& holder);
    // The window notes what it tells a page of the pointer; a page passes
    // what fell on a frame of its on (to_frame_under), and the window gives
    // that to the page in the frame (hear_to_frame). What the reader types
    // goes to the page in a frame when that is where they last pressed
    // (keys_page): the window sends it there itself.
    void note_pointer_told(Tab& tab, news::PageNews const& news, std::vector<std::uint8_t> const& bytes);
    void hear_to_frame(std::shared_ptr<Engine> const& engine, asks::ToFrame& asked);
    Tab* keys_page(Tab& tab, news::PageNews const& news);
    std::uint64_t away_frame_under(int x, int y);
    bool to_frame_under(news::PageNews const& news, int x, int y);
    void to_frame(std::uint64_t number, news::PageNews const& news, bool takes_keys = false);
    std::uint64_t extensions_seen = ~std::uint64_t { 0 };
    std::map<std::string, std::uint64_t> extensions_running; // those for Firefox, with their revisions
    bool startup_greeted = false;
    // The room a page that is shown nowhere is laid out in.
    static Rect side_page_rect() { return Rect { 0, 0, 1024, 768 }; }
    // The room a tab's page has: the window's content for a tab of the
    // strip, a popup's own panel, and for a page shown nowhere the above.
    Rect room_of(Tab const& tab) const { return tab.panel ? tab.panel_room : tab.framed ? tab.frame_room : tab.side ? side_page_rect() : page_rect(); }

    void stop_side_page(SidePage& page);

    // An offscreen document that has loaded is told of to whoever asked for
    // it: until then its listeners are not there to hear what it is sent.
    void tend_offscreen_pages();
    // Whether what is installed has changed since the shell last brought
    // its backgrounds and toolbar buttons in line with it: a step owed,
    // which an extension with no background would otherwise wait for
    // until something else woke the shell.
    bool extensions_unsynced() const
    {
        return !engine_self && extensions && extensions->changes() != extensions_seen;
    }
    // --- An extension's sign-in (identity.launchWebAuthFlow) ----------------------
    // The extension names a page of a service, where the reader signs in
    // and lets the extension act for them; the service then sends the
    // browser to an address that is the extension's alone and no site at
    // all (ext::identity_redirect_address), with the outcome written in
    // it. The page is opened in a tab — or, where the extension asks for no
    // reader, in a page shown nowhere — and its requests are watched for
    // that address (ext::Requests::watch_flow). Reached, the page is closed
    // and the extension handed the address; a tab the reader closes first
    // is their no, and a page shown nowhere that loads and is not sent
    // there needs the reader.
    struct AuthFlow {
        std::uint64_t number = 0;
        std::string extension;
        std::uint64_t caller = 0; // who waits for the answer, and under which number
        std::uint64_t reply = 0;
        std::uint64_t tab = 0; // the tab it is in; 0: a page shown nowhere
        std::uint64_t came_from = 0; // the tab that was in front, which is in front again after
        bool firefox = false;
        bool ends_at_load = true; // of one shown nowhere: it has failed once its page has loaded
        double until = 0; // and in any case by then, on the window's clock (script_now)
    };
    std::vector<AuthFlow> auth_flows;
    std::optional<std::uint64_t> pending_flow; // the one just begun, whose reply's number comes next
    std::uint64_t next_flow = 1;
    // Whether the page of a sign-in tried where nothing is shown has come
    // to rest.
    bool flow_page_loaded(AuthFlow const& flow) const;
    // Whether a sign-in has a step owed now: one that reached its end, or
    // one tried where nothing is shown that has failed — its page loaded,
    // or its time ran out. (The time itself is a timer of the window's:
    // next_flow_ms.)
    bool flows_waiting() const;
    std::optional<double> next_flow_ms() const;

    ext::ApiAnswer identity_call(ext::Installed const& installed, std::uint64_t caller, std::string const& method, JsonValue const& args);

    // One step of the sign-ins under way: one that reached its end is
    // answered with the address and its page closed; one whose tab the
    // reader closed, or whose page shown nowhere came to rest elsewhere,
    // is answered with the refusal. Whether anything was done.
    bool tend_flows();

    // Whether an offscreen document's coming has yet to be told.
    bool offscreen_untold() const
    {
        return std::any_of(side_pages.begin(), side_pages.end(), [](SidePage const& page) { return page.offscreen && page.reply != 0; });
    }
    // offscreen.createDocument, closeDocument and hasDocument: one document
    // an extension, in a page of its own that is shown nowhere.
    std::optional<ext::ApiAnswer> pending_offscreen; // set: the answer to createDocument comes when the document has loaded
    ext::ApiAnswer offscreen_call(ext::Installed const& installed, ext::Loaded const& loaded, std::uint64_t caller, std::string_view verb,
        std::optional<std::string> const& wanted);

    // The backgrounds brought in line with what is installed and on: called
    // every turn of the shell's, and does its work when the list changed.
    void sync_extension_pages();
    // The address of an extension's background; empty where it has none, or is off.
    std::string background_address(ext::Installed const& entry) const;
    // Those that will be started, known to be coming before any page is open.
    void expect_backgrounds();

    // --- The extensions' buttons on the toolbar -----------------------------------
    // An extension whose manifest gives it one (`action`, `browser_action`,
    // `page_action`) has a button: its picture, its title, a page to open
    // when it is pressed or else an event for its background, and what its
    // scripts have since said of each — for every tab, or for one.
    struct ExtensionButton {
        std::string extension;
        std::uint64_t revision = 0;
        std::string name;
        std::shared_ptr<Bitmap const> icon; // null: none this draws
        struct Said {
            std::optional<std::string> title;
            std::optional<std::string> popup; // a path of the extension's; empty: none
            std::optional<std::string> badge;
            std::optional<bool> enabled;
        };
        Said everywhere; // the manifest's, and what a script set for every tab
        std::map<std::uint64_t, Said> in_tab;
        Color badge_color { 0x55, 0x5e, 0x70, 0xff };

        template<typename Value>
        std::optional<Value> said(std::uint64_t tab, std::optional<Value> Said::* member) const
        {
            if (auto const one = in_tab.find(tab); one != in_tab.end() && (one->second.*member))
                return one->second.*member;
            return everywhere.*member;
        }
        std::string title_for(std::uint64_t tab) const { return said(tab, &Said::title).value_or(name); }
        std::string popup_for(std::uint64_t tab) const { return said(tab, &Said::popup).value_or(std::string()); }
        std::string badge_for(std::uint64_t tab) const { return said(tab, &Said::badge).value_or(std::string()); }
        bool enabled_for(std::uint64_t tab) const { return said(tab, &Said::enabled).value_or(true); }
    };
    std::vector<ExtensionButton> extension_buttons;
    std::uint64_t badges_seen = 0; // the rules' counts, as the buttons last showed them

    // What stands on a button's badge for a tab: what the extension's
    // script put there, or — for one that asked for it — how many requests
    // its rules acted on in the tab's page.
    std::string badge_text(ExtensionButton const& button, std::uint64_t tab) const;

    // An extension's picture for its button, from its package: a PNG of the
    // size nearest the button's. Null for none, or one this does not draw.
    static std::shared_ptr<Bitmap const> extension_picture(ext::Loaded const& extension, std::string const& path);

    // The buttons brought in line with the extensions that are on; one that
    // stays keeps what its scripts said of it.
    // --- The extensions' keyboard commands ---------------------------------------
    // A shortcut an extension's manifest suggests for one of its commands
    // (`commands`): pressed with the keys in the page, it is a command for
    // the extension — or, for the command that stands for its button, a
    // press of the button — and not a key of the page's.
    struct ExtensionCommand {
        std::string extension;
        std::string name;
        KeyEvent chord;
    };
    std::vector<ExtensionCommand> extension_commands;

    // A shortcut as a manifest writes one ("Ctrl+Shift+Y", "Alt+Period"):
    // one or two of Ctrl, Alt and Shift — Ctrl or Alt among them — and a key.
    static std::optional<KeyEvent> command_chord(std::string_view text);

    // Whether the key is an extension's command, which is then carried out.
    bool run_extension_command(KeyEvent const& key);

    void sync_extension_buttons(std::vector<ext::Installed> const& list);

    static std::optional<std::size_t> extension_button_at(ChromeLayout const& c, int x, int y);

    // The button pressed: its page opens — as a tab over the one in front,
    // which is the tab its script means by the one in front — or, with no
    // page, its extension is told it was pressed. Pressed again while its
    // page is the tab in front, the page closes.
    void press_extension_button(std::size_t which);

    // --- An extension's popup -------------------------------------------------------
    // The page an extension's button opens: a page of the extension's own,
    // in a panel that hangs under the button, as large as its document
    // asks to be (between the least and the most both stores allow). It is
    // a side page that is shown — in an engine of its own, in no tab — and
    // has the keys while it is open. A press outside it closes it, and so
    // do Escape, its own window.close(), and the tab it was opened over
    // leaving the front.
    struct OpenPanel {
        std::string extension;
        std::size_t button = 0; // the button it hangs under
        std::uint64_t over = 0; // the tab it was opened over
        std::shared_ptr<Bitmap const> picture; // its page as last painted
        std::uint64_t pictures_taken = 0;
        // Its page has loaded and has the room its document asks for: from
        // then on it is drawn.
        bool settled = false;
        int turns = 0; // taken while it was not
        int narrowed = 0; // how often it was made narrower
        int buttons = 0; // of the pointer, pressed on it and not yet let go
        bool pointer_on = false;
    };
    std::optional<OpenPanel> panel;
    // A script's commands are for the popup, and not for the tab in front.
    bool address_panel = false;

    SidePage* panel_page();
    // Whether the popup is over the tab in front: over any other it is
    // already as good as closed (tend_panel closes it at the next turn).
    bool panel_live() const { return panel && active < tabs.size() && tabs[active].id == panel->over; }
    Tab* panel_tab();
    Tab const* panel_tab() const;
    // The least and the most room a popup's page is given, in the frame's pixels.
    int panel_least() const { return std::max(1, static_cast<int>(25 * scale)); }
    int panel_most_width() const { return std::max(panel_least(), std::min(static_cast<int>(800 * scale), width - 2 * theme.padding)); }
    int panel_most_height() const { return std::max(panel_least(), static_cast<int>(600 * scale)); }

    void open_panel(std::size_t button, ext::Installed const& installed, net::Url const& url, std::uint64_t over);

    void close_panel();

    // Where the panel is: under its button, its right edge on the button's,
    // and inside the window.
    Rect panel_rect(ChromeLayout const& c) const;
    // Its page's part of that: all but the border.
    Rect panel_page_rect(ChromeLayout const& c) const;
    bool on_panel(int x, int y) const { return panel && panel->settled && panel_rect(layout_chrome()).contains(x, y); }
    std::pair<int, int> to_panel(int x, int y) const;

    // The popup's page as it is painted now, taken where it is new.
    bool take_panel_picture();

    // Whether there is a step of keeping the popup still to take: it is not
    // shown yet, or the tab it was opened over is no longer in front.
    bool panel_unsettled() const
    {
        return panel && (!panel->settled || !panel_live());
    }

    // One step of keeping the popup: closed when its tab has left the
    // front, its picture taken, and its room made what its document asks
    // for — as wide as the document reaches when it is laid out in the
    // least room there is, and then as tall as it is at that width. Its
    // page is trusted on its size only for a picture painted in the room it
    // has now. Whether anything was done.
    bool tend_panel();

    void paint_panel(ChromeLayout const& c);

    // --- An extension's side panel --------------------------------------------------
    // A page of the extension's own kept open beside the page in front,
    // down the right of the window under the toolbar: Chrome's side_panel
    // and Firefox's sidebar_action. Like the popup it is a side page that
    // is shown, in an engine of its own and in no tab; unlike the popup it
    // stays while the tabs change, takes its room from the page (the page
    // is that much narrower) and is closed only by its cross, its
    // extension or the reader. A strip over it names it, and its edge is
    // dragged to make it wider or narrower.
    struct OpenDock {
        std::string extension;
        std::string path; // the page it shows, as the extension names it
        std::string title;
        std::shared_ptr<Bitmap const> icon;
        std::shared_ptr<Bitmap const> picture; // its page as last painted
        std::uint64_t pictures_taken = 0;
        int turns = 0; // taken while it had no picture of the room it has
        int buttons = 0; // of the pointer, pressed on its page and not yet let go
        bool pointer_on = false;
        bool keys = false; // the keyboard is its page's: it was pressed last
        bool sizing = false; // its edge is being dragged
        bool close_hot = false; // the pointer is over its cross
        bool close_pressed = false;
    };
    std::optional<OpenDock> dock;
    // How wide the reader dragged it, in CSS pixels; 0: as wide as it comes.
    int dock_width = 0;
    // A script's commands are for the side panel, and not for the tab in front.
    bool address_dock = false;

    SidePage* dock_page();
    Tab* dock_tab();
    Tab const* dock_tab() const;
    // Its width in the frame's pixels: between 240 and 640 CSS pixels, and
    // never more than half the window.
    int dock_wide() const;
    // Its parts: a line down its left edge, the strip, a line under the
    // strip, and its page below.
    Rect dock_strip_rect(ChromeLayout const& c) const;
    Rect dock_page_rect(ChromeLayout const& c) const;
    Rect dock_close_rect(ChromeLayout const& c) const;
    // Where a press begins a drag of its edge: a few pixels either side of the line.
    Rect dock_edge_rect(ChromeLayout const& c) const;
    std::pair<int, int> to_dock(ChromeLayout const& c, int x, int y) const;

    // What an extension's script said of its side panel (sidePanel.setOptions,
    // sidebarAction.setPanel): for every tab, and for one tab over that.
    struct DockSaid {
        std::optional<std::string> path;
        std::optional<bool> enabled;
    };
    std::map<std::string, DockSaid> dock_said;
    std::map<std::pair<std::string, std::uint64_t>, DockSaid> dock_said_in_tab;
    // The extensions whose button opens their side panel
    // (sidePanel.setPanelBehavior), and the titles scripts gave their panels.
    std::set<std::string> dock_on_button;
    std::map<std::string, std::string> dock_titles;

    // The page an extension names for its side panel over a tab: what its
    // script set for the tab, else for every tab, else its manifest's;
    // empty when it has none, or has turned it off there.
    std::string dock_path_for(ext::Loaded const& loaded, std::uint64_t tab) const;
    std::string dock_path_of(ext::Loaded const& loaded) { return dock_path_for(loaded, front_tab_for_extensions()); }
    // The name over an extension's side panel: what its script gave it,
    // else its manifest's (sidebar_action.default_title), else the
    // extension's own name.
    std::string dock_title_of(ext::Installed const& installed, ext::Loaded const& loaded) const;

    // The extension is told its side panel opened or closed.
    void tell_of_dock(std::string const& extension, std::string const& path, bool opened);

    // --- What an extension asks for while it runs (the permissions API) ------------
    // Its manifest names what it may ask for later. It asks from a press of
    // the reader's; what neither browser puts a question about is granted
    // at once, and the rest is asked in the bar under the toolbar, one
    // question at a time, in the words the reader was shown when they added
    // the extension.
    struct AccessAsk {
        std::string extension;
        std::string name;
        std::uint64_t caller = 0;
        std::uint64_t reply = 0;
        ext::Access wanted;
        std::vector<std::string> lines; // what it would be let do
        std::chrono::steady_clock::time_point asked;
    };
    std::deque<AccessAsk> access_asks;
    std::optional<bool> planned_access; // Browser::plan_access_answers
    bool pending_access = false; // the last of them is new, and its reply's number comes next
    // A press this soon after a question came up was meant for what was there
    // before it: a page may choose the moment it asks.
    static constexpr std::chrono::milliseconds question_too_soon { 500 };
    std::uint64_t questions_put = 0;
    std::string question_up; // the question on the bar, and since when
    std::chrono::steady_clock::time_point question_up_since;
    // Which question the bar has now, told from every other; empty for none.
    std::string question_identity() const;
    void note_question();
    // How much longer the question's "Allow" is not to be taken.
    std::chrono::milliseconds question_wait();

    // How often the reader closed a site's question with no answer, by site and
    // what it asked for. At the third the site is not let ask again while the
    // browser runs, or until the reader says something of it.
    static constexpr int most_closed = 3;
    std::map<std::pair<std::string, std::string>, int> questions_closed;
    bool asked_too_often(std::string const& site, std::string const& what) const;

    ext::ApiAnswer access_call(ext::Installed const& installed, ext::Loaded const& loaded, std::uint64_t caller, std::string const& method, JsonValue const& args);

    // The reader's answer to the first of them.
    void answer_access_ask(bool allowed);

    // What a script says of its extension's side panel: Chrome's sidePanel
    // and Firefox's sidebarAction, which is the same panel under other names.
    ext::ApiAnswer side_panel_call(ext::Installed const& installed, ext::Loaded const& loaded, std::string const& method, JsonValue const& args);

    void open_dock(ext::Installed const& installed, ext::Loaded const& loaded, std::string const& path);

    void close_dock();

    // An extension's side panel opened, or closed when it is the one open;
    // false when the extension has none. By the extension, and by its
    // button on the toolbar.
    bool toggle_dock(std::size_t which) { return which < extension_buttons.size() && toggle_dock_of(std::string(extension_buttons[which].extension)); }
    bool toggle_dock_of(std::string const& id);

    // Firefox opens an extension's sidebar when the extension is installed,
    // so that the reader sees what was added; a manifest turns that off
    // with `open_at_install`. (Chrome's side_panel never opens by itself.)
    void dock_at_install(std::string const& id);

    // The extensions that have a side panel to show beside the tab in
    // front, by the names over their panels: the rows of the menu's "Side
    // panels", which is the way to a panel whose extension has no button.
    std::vector<std::pair<std::string, std::string>> docks_offered();

    // The side panel's page as it is painted now, taken where it is new.
    bool take_dock_picture();

    // Whether its picture is of the room it has now.
    bool dock_current() const;
    // Whether there is a step of keeping the side panel still to take: its
    // page has not been painted in the room it has. (A page that never
    // paints is not waited for without end.)
    bool dock_unsettled() const { return dock && dock_tab() && !dock_current() && dock->turns < 400; }

    // One step of keeping the side panel: its page given the room the
    // window has for it, and its picture taken. Whether anything was done.
    bool tend_dock();

    void paint_dock(ChromeLayout const& c);

    // Whether a key is the side panel's page's: it has the keyboard, and
    // the key is no command of the window's (those keep working while a
    // side panel is typed in — a new tab, the address bar, a reload).
    bool dock_takes(KeyEvent const& key) const;

    void dock_key(KeyEvent const& key);

    // What a press of the other button on an extension's button offers.
    void open_extension_button_menu(std::size_t index, int x, int y);

    // A key for the popup: Escape closes it, and any other is its page's.
    void panel_key(KeyEvent const& key);

    // What a script says of its extension's button (the `action` API).
    ext::ApiAnswer extension_button_call(ext::Installed const& installed, ext::Loaded const& loaded, std::string const& method,
        JsonValue const& args);

    // A step of loading for the first background that has one to take, where
    // the backgrounds' engines have no threads of their own.
    // Whether this thread is inside a background's own turn: a
    // background is never entered a second time from within itself.
    bool in_side_pages = false;
    bool tick_side_pages();
    bool run_side_pages();
    // A request is waiting, on this thread, for the answer of a listener
    // in a background that runs on this thread too (ext/Requests.h): every
    // background is given a turn. False when that cannot be done from here.
    bool requests_pump_set = false;
    bool pump_side_pages();
    std::optional<double> next_side_timer_ms() const;
    bool side_pages_busy() const;

    // What the host has left for an extension's page in this tab is handed
    // to its realm, on the thread that is the page's. Whether any was.
    bool hand_extension_events(Tab& tab);
    // --- The extension API's tabs and windows --------------------------------------
    // These calls are the shell's to answer, since the tabs are its: a page's
    // host hands each on (ask_of_shell), and the answer goes back over the
    // bus as the reply its script is waiting for.

    // Whether a tab is there at all for an extension: one in a private tab
    // only for an extension the reader let into those.
    bool extension_sees(ext::Installed const& extension, Tab const& tab) const
    {
        return extension.works_in(is_private(tab.container));
    }

    // The tab extensions take to be the one in front: an extension's popup
    // is over it and is none itself.
    std::uint64_t front_tab_for_extensions();

    // The cookie store a tab's pages use, as extensions name it (ext/Api.h).
    std::string cookie_store_of(Tab const& tab, bool firefox) const;

    // --- Containers as Firefox's extensions see them (contextualIdentities) ---------
    // A container's color there is one of nine names. Ours is any color:
    // it is said as the nearest of the nine, with its own code beside it.
    struct IdentityColor {
        std::string_view name;
        Color color;
    };
    static std::span<IdentityColor const> identity_colors();

    static std::string_view identity_color_name(Color const color);

    static std::string identity_json(Browser::Container const& container);

    // The extensions that asked to know the containers hear of one made,
    // changed or taken away, whoever did it.
    void tell_extensions_of_containers(std::vector<Browser::Container> const& before);

    ext::ApiAnswer identities_call(ext::Loaded const& extension, std::string const& method, JsonValue const& args);

    // --- proxy ------------------------------------------------------------------------
    // How far an extension may decide the proxy, in the API's words.
    std::string proxy_level_for(std::string_view extension) const;

    // A proxy as Chrome's rules write one.
    static std::string proxy_rule_json(net::ProxyServer const& server);

    // The proxy settings in force, as the API tells an extension of them:
    // the value the controlling extension gave, as it gave it, to one that
    // speaks its dialect; else what is in force in the asker's own.
    std::string proxy_value_for(bool firefox) const;

    // What is in force is put in force, and when it is another extension's
    // doing than it was, or another value, the extensions that asked to
    // decide the proxy hear of it: each with how far it may decide now.
    void proxy_control_changed();

    ext::ApiAnswer proxy_call(ext::Loaded const& extension, std::string const& method, JsonValue const& args);

    // --- browsingData ---------------------------------------------------------------
    // What the reader's own "clear browsing data" clears, cleared for an
    // extension the reader installed that asked to: since a moment, of the
    // kinds named, and for Firefox within the hosts or the cookie store
    // named. What is kept nowhere here (passwords, what forms were filled
    // with, plugins' data) is cleared by being asked.
    ext::ApiAnswer browsing_data_call(ext::Loaded const& extension, std::string const& method, JsonValue const& args);

    // The cookie stores there are tabs in, each with its tabs; the reader's
    // own is always there.
    std::string cookie_stores_json(ext::Installed const& installed);

    // --- The windows extensions are told of --------------------------------------
    //
    // The browser has one window of its own. What an extension asks to open
    // as a window is a window to every extension — with a number, its tabs,
    // one of them in front, and its events — whose tabs the reader finds in
    // the strip. A window is there for as long as a tab is in it; the first
    // is where every tab the reader opens goes.

    struct WindowMade {
        std::string type = "normal";
        std::string state = "normal";
        std::optional<int> left, top, width, height; // as asked for
    };
    std::map<std::uint32_t, WindowMade> windows_made;
    std::uint32_t next_window = 2;
    std::map<std::uint32_t, std::uint64_t> window_fronts; // the tab last in front in each
    std::set<std::uint32_t> windows_closing; // closed as a whole, for the events of their tabs
    struct TabMoved {
        std::uint64_t id = 0;
        std::uint32_t from_window = 1;
        std::uint32_t to_window = 1;
        std::size_t from = 0;
        std::size_t to = 0;
    };
    std::vector<TabMoved> tab_moves; // not yet told
    bool quiet_moves = false; // a step of a move that is told as one

    // The tab in front is its window's front one, seen now.
    void note_front();
    std::vector<std::uint32_t> extension_windows() const;
    std::uint32_t focused_window() const { return active < tabs.size() ? tabs[active].window : 1; }
    // The tab in front in a window: the one the reader sees, where it is
    // that window's; else the one last in front there, or its first.
    std::uint64_t front_of_window(std::uint32_t window);
    std::size_t place_in_window(Tab const& tab) const;
    // Where in the strip a tab goes to stand at a place in a window (the
    // end, for none or one past it), `without` not counted.
    std::size_t strip_position(std::uint32_t window, std::optional<std::size_t> place, Tab const* without = nullptr) const;
    // A tab taken to a place in a window. Pinned tabs stay the strip's
    // first, whoever asks.
    void take_tab_to(std::uint64_t id, std::uint32_t window, std::optional<std::size_t> place);

    // An internal page's address as an extension knows it: one written for
    // Chrome looks for Chrome's names of them.
    static constexpr std::pair<std::string_view, std::string_view> internal_names[] = {
        { "newtab", "newtab" }, { "addons", "extensions" }, { "settings", "settings" }, { "downloads", "downloads" },
        { "bookmarks", "bookmarks" }, { "history", "history" }, { "sashfold", "version" },
    };
    static std::string told_address(bool chrome, net::Url const& url);

    // The address a tab's page has, as extensions are told it: where a load
    // ended up, but for a page of the browser's own the one it was asked by.
    static net::Url const& page_address(HistoryEntry const& entry) { return entry.internal ? entry.url : entry.final_url; }

    // A tab as the API describes one. Its address and title only for an
    // extension that may know them: one with the "tabs" permission or
    // access to the site, and always for its own pages. `loading` says the
    // status an event tells of, where the tab is past it already.
    bool may_know(ext::Loaded const& extension, net::Url const& url) const;
    std::string tab_json(Tab& tab, ext::Loaded const& extension, std::optional<bool> loading = std::nullopt);
    std::string tab_json_as(Tab& tab, bool chrome, bool with_store, std::optional<bool> loading, std::function<bool(net::Url const&)> const& known);

    // The tabs an extension may see, in the strip's order.
    std::vector<Tab*> tabs_for(ext::Installed const& extension);

    std::string window_json(ext::Loaded const& extension, std::uint32_t window, bool with_tabs);

    // An address an extension asks a tab to go to: one of its own pages
    // (from its root, or for Firefox from the page that asks), an address
    // of the web, or a page of the browser's that does nothing by being
    // opened. Never a script, a local file or another extension's page.
    static std::optional<net::Url> extension_destination(ext::Loaded const& extension, std::string const& text, std::string const& from, std::string& refused);
    static std::optional<net::Url> extension_destination(ext::Loaded const& extension, std::string const& text);

    std::string zoom_told(Tab const& tab) const;
    std::string zoom_settings_json(Tab const& tab) const;

    // What a call says of a window's kind, place and size; the words of
    // what is wrong with it.
    static std::string shape_window(WindowMade& window, JsonValue const* said);

    // tabs.create and windows.create: the tabs, where they are asked for.
    ext::ApiAnswer create_for_extension(ext::Installed const& installed, ext::Loaded const& extension, ext::Context const& caller, std::uint32_t here,
        bool in_new_window, JsonValue const* props);

    ext::ApiAnswer extension_shell_call(std::uint64_t caller_id, std::string const& method, std::string const& args_json);

    // A tab's page as it is drawn now: its engine's last picture, or, where
    // the pages are the shell's own, the page's part of the window's frame.
    std::shared_ptr<Bitmap const> tab_picture(Tab& tab);

    // A frame's document asked for, with extensions told that it is on its
    // way; and what came of it, for when the frame is there to be told of.
    std::optional<bindings::FrameDocument> frame_followed(Tab& tab, dom::Element const& iframe, net::Url const& base,
        std::optional<net::Url> const& target, std::function<std::optional<bindings::FrameDocument>()> const& load);

    // webNavigation.getAllFrames and getFrame: the frames of a tab's page
    // are known where the page runs, so the page answers.
    struct FramesQuery {
        std::optional<std::int64_t> frame; // one frame; none: all of them
        std::string document; // the one frame, by its document
        bool one = false;
        bool chrome = true;
        std::uint64_t tab = 0; // as extensions number it
        std::uint64_t to = 0;
        std::uint64_t reply = 0;
    };
    std::optional<FramesQuery> pending_frames;
    std::uint64_t pending_frames_tab = 0;
    void answer_frames(Tab& tab, FramesQuery const& query);

    std::optional<Injection> pending_injection;
    std::uint64_t pending_injection_tab = 0;

    // The file kinds Chrome takes for a script and for a style sheet.
    static bool file_kind_fits(std::string_view file, bool sheet);

    // scripting.executeScript, insertCSS and removeCSS, the methods of tabs
    // before them, and userScripts.execute, as Extension.js hands them on:
    // the files read, and the rest held for the page.
    ext::ApiAnswer read_injection(ext::Installed const& installed, ext::Loaded const& extension, ext::Context const& caller, std::uint64_t caller_id,
        JsonValue const& args, Tab* tab);

    // Whether the reader let the extension onto this tab by pressing its
    // button there ("activeTab"): for the page the tab showed then.
    std::map<std::pair<std::string, std::uint64_t>, std::string> button_presses; // (extension, tab) → the page's origin
    // What a press is for: the page's origin, or for a page with none of
    // its own (a local file) that one address.
    static std::string page_identity(net::Url const& url);
    bool button_grants(ext::Installed const& installed, Tab const& tab) const;

    // The documents a tab's page is made of, for what is sent into them:
    // the page's own first, and then its frames'.
    struct PagePart {
        std::uint64_t frame = 0;
        std::uint64_t parent = 0;
        bindings::Realm* realm = nullptr;
        dom::Element const* holder = nullptr;
        net::Url url;
        std::string document;
        bool failed = false; // it stands for one that did not come
    };
    static std::vector<PagePart> page_parts(Tab& tab);
    // The address a document is judged by: a document with none of its own
    // (about:blank, srcdoc, data:, blob:) is its container's.
    static net::Url judged_by(std::vector<PagePart> const& parts, PagePart const& part);
    // What is wrong with sending it there; nothing when it may be.
    static std::string injection_refused(Injection const& injection, ext::Manifest const& manifest, std::vector<PagePart> const& parts, PagePart const& part);

    // The sheets an extension puts on a document: none of the page's
    // scripts sees them, and what they say of the page changes no element.
    static void put_host_sheet(bindings::Realm& over, dom::Document::HostSheet const& sheet, bool once);
    // The one put on last of those, as both browsers take them off.
    static void take_host_sheet(bindings::Realm& over, dom::Document::HostSheet const& sheet);

    // The injection run in this tab's page, on the thread that is the
    // page's: the documents it is for found, each judged, its style sheets
    // put on or its scripts run in each, and the answer made of what they
    // came to once the last of them has said.
    void run_injection(Tab& tab, Injection const& injection);
    std::uint64_t injections_made = 0;
    // One document's part of an injection has come to something; with the
    // last of them the asker is told.
    void injection_answered(Tab& tab, std::uint64_t number, std::uint64_t in_frame, std::string const& result, std::string const& error);
    // A frame's document is gone, and with it what it had still to say.
    void injections_leave_frame(Tab& tab, std::uint64_t in_frame, std::string const& document);
    // The page they waited for has come, or none will.
    void run_waiting_injections(Tab& tab, bool at_start_alone);

    // A page's call for the shell: asked of it here, and the answer left
    // on the bus for the page that called, under the reply's number.
    void answer_extension_call(std::uint64_t caller, std::uint64_t reply, std::string const& method, std::string const& args_json);

    // What the tabs were when extensions were last told of them, and the
    // telling: a tab that came, went, changed or came to the front since
    // is an event of the API for every extension that may see it.
    struct TabSeen {
        std::uint64_t id = 0;
        std::uint32_t window = 1;
        std::string url;
        std::string title;
        std::string icon;
        std::string zoom;
        bool loading = false;
        bool pinned = false;
        bool private_tab = false;
        bool highlighted = false;
        bool may_discard = true;
        std::uint64_t loads = 0;
        bool commit_told = true; // that its load brought a document was said
        bool operator==(TabSeen const&) const = default;
    };
    std::vector<TabSeen> tabs_seen;
    struct WindowsSeen {
        std::map<std::uint32_t, std::uint64_t> fronts;
        std::uint32_t focused = 0; // 0: none of the browser's
        bool operator==(WindowsSeen const&) const = default;
    };
    WindowsSeen windows_seen;

    std::vector<TabSeen> tabs_now();
    WindowsSeen windows_now();
    // Whether there is something about the tabs that extensions that are
    // running have not been told yet: a turn of the shell's is owed.
    bool extension_tabs_news();

    // A download as the downloads API tells of it.
    static std::string download_item(DownloadEntry const& entry);
    // What the downloads were when extensions were last told of them, and
    // the telling: one that began, changed its state or was taken off the
    // list since, to every extension that asks for "downloads".
    struct DownloadSeen {
        DownloadState state = DownloadState::Done;
        std::string path;
    };
    std::map<std::uint64_t, DownloadSeen> downloads_as_told;
    std::uint64_t downloads_told = ~std::uint64_t { 0 };
    void tell_extensions_of_downloads();

    void tell_extensions_of_tabs();

    bool extension_events_waiting() const;

    // --- An extension's scripts in a page of the web -------------------------------

    // Whoever leaves a part of an extension an event wakes the loop its
    // page runs on.
    std::function<void()> extension_waker() const;
    std::shared_ptr<ExtensionMember> join_extensions(ext::Context joining);
    std::shared_ptr<PageAway> const& window_away() const; // null but in a process of pages

    // An extension's own page, in a tab, in no tab (its background, its
    // popup) or in a frame of any page (`holder` is the element it is in):
    // the hooks its realm is made with are given the extension's part, and
    // the page a place on the bus, which is returned. Null, with the hooks
    // as they were, where `origin` — the document's — is no extension's
    // that is on here.
    std::shared_ptr<ExtensionMember> dress_extension_page(Tab& tab, bindings::HostHooks& hooks, net::Url const& page_url, net::Url const& origin,
        dom::Element const* holder = nullptr);

    // The world an extension's scripts run in over this tab's page, made
    // the first time one of them is to run there: the page's hooks, without
    // the page's own policy over scripts, and with the part of the
    // extension API a script in a page has.
    // `user_world` names one of the extension's worlds for user scripts
    // (ext/Scripts.h) in place of the world its own scripts share: a
    // script there has no part of the API but the messages the extension
    // let that world send it.
    bindings::Realm& content_world(Tab& tab, ext::Installed const& installed, std::shared_ptr<ext::Loaded const> const& loaded,
        bindings::Realm* inner = nullptr, dom::Element const* holder = nullptr, std::optional<std::string> const& user_world = std::nullopt);

    // An extension's style sheet as a document holds it: ahead of the
    // page's own in Chrome, whose relative addresses are then the page's
    // too; after them in Firefox, with a file's its own.
    static dom::Document::HostSheet extension_sheet(ext::Installed const& installed, std::string key, std::string text, std::string const& path, bool user);

    // A content script about to run, as the timeline has it (core/Timeline.h).
    void note_content_script(Tab& tab, dom::Element const* holder, ext::RunAt when, std::string const& name, bool main_world);

    // The scripts extensions have for this page that run at this point of
    // its loading, each in its extension's world (or, for one that asks,
    // among the page's own); and at the first point, their style sheets.
    // `inner` and `holder` name one of the page's frames — its realm, and
    // the element it is in — in place of the page's own document.
    void run_content_scripts(Tab& tab, ext::RunAt when, bindings::Realm* inner = nullptr, dom::Element const* holder = nullptr,
        std::string const* only = nullptr);
    // An extension for Firefox that starts runs its scripts in the pages
    // there already, as Firefox does and Chrome does not; one that stops has
    // no more to do with them. (In the page's own shell.)
    void extension_started_over_page(Tab& tab, std::string const& id);
    void extension_stopped_over_page(Tab& tab, std::string const& id);
    std::shared_ptr<Engine> make_engine(Tab const& tab, Rect const& rect, std::optional<PageKind> kind = std::nullopt, std::string site = {});
    // The shell that is an engine's page, made from what the engine was set
    // up with: on the engine's own thread.
    static std::unique_ptr<Browser> make_page(EngineSetup setup, Engine& engine);
    // What the window gives a tab's page to begin with, and the page taking
    // it, which its shell does before anything else.
    begin::Page page_beginning(Tab const& tab, Rect const& rect, bool blank, bool shown) const;
    begin::OwnPages own_pages_beginning() const;
    void begin_as(begin::Page& page, begin::OwnPages& own, Reached& reached);

    // The shell that is the page of the tab in front, to be read in place;
    // none where the shell is whole. A page with a thread of its own is
    // held between two turns of its loop for as long as this lives — which
    // waits for the turn under way to end, so this is for a script's and an
    // instrument's questions, and never for the window's own loop.
    struct FrontPage {
        Browser* page = nullptr;
        std::unique_lock<std::mutex> held;
        explicit operator bool() const { return page != nullptr; }
        Browser* operator->() const { return page; }
    };
    FrontPage front_page() const;

    // What a script or an instrument asks of a page in front that is in another
    // process, where it cannot be read in place: answered there by the same
    // function of Browser, by its name. Nothing for any other page, and for one
    // that was not started to be asked (SASHFOLD_PAGE_PROBE=1).
    std::optional<std::vector<std::string>> probe(std::string_view what, std::vector<std::string> with = {}) const;
    std::optional<std::vector<std::string>> probe_of(Tab const& tab, std::string_view what, std::vector<std::string> with = {}) const;
    std::optional<line::Lies> probe_layout() const;
    mutable std::uint64_t picture_frames_away = 0; // as last answered
    // And in the page; `done` may be called later.
    static void probed(Browser& page, std::string const& what, std::vector<std::string> const& with, std::function<void(std::vector<std::string>)> done);

    // A job for the page in front whose doing is waited for: what a script
    // or an instrument asks and then reads the answer of.
    void call_front(std::function<void(Browser&)> const& job);

    // A page with no thread of its own paints itself, where something
    // changed, and keeps the picture for the shell that asked.
    static void paint_for_shell(Browser& shell);

    // The page in front paints itself, where something changed, and the
    // shell takes the picture: whole, or with only a video's frame new.
    void take_picture();

    // What this engine's page has to tell the shell it is a tab of.
    Said say();

    // The shell takes what a tab's engine said into its mirror of the tab.
    Where where_now();
    void say_where();
    // What the tab with this document shows, for whoever hears from a script
    // in it.
    void say_tab_shown(dom::Document const* document); // an engine's, to its shell
    std::optional<Where> where_said; // the last of those
    bool say_again = false; // all of it, though none of it is news to this page: another spoke for the tab
    bool hear_where(Tab& tab, Where where); // whether anything is new
    void hear_wheres();
    void hear(Tab& tab, Said said);

    // A job for a tab's page, done in its engine; then what the page says
    // of itself is heard. The page is first told what of the shell's it
    // keeps a copy of and has not heard the last of.
    // The reader takes a tab elsewhere: whatever its page's script is doing
    // ends, as a page's script does in any browser when the page is left —
    // or the page's thread would never come to what is asked next. The
    // job asked next says script_left() first.
    void leave_script(Tab& tab);
    void script_left();

    void ask(Tab& tab, std::function<void(Browser&)> const& job, bool a_move = false);
    // The same for news, which a page hears wherever it is. (A job is for a
    // page in this process: one in another is told its room, and no more.)
    void ask(Tab& tab, std::shared_ptr<std::vector<std::uint8_t> const> const& news, bool a_move = false);
    void ask(Tab& tab, std::function<void(Browser&)> const& job, std::vector<std::uint8_t> const* news, bool a_move);

    // An engine's page takes the zoom levels the shell keeps: its own page
    // is laid out again where its site's has changed (ensure_fresh).
    void take_zoom(std::map<std::string, int> levels, int normal);

    // An engine's page takes the room it has in the window and the
    // display's scale, when either is not what it had.
    void take_room(Rect const& rect, float to_scale);

    // The loop of an engine that has a thread of its own: the page's shell
    // made here, then turn after turn what the window's loop did for a page
    // when it did everything — the jobs handed over, a step of loading, the
    // timers due, the page painted — and what the page says published for
    // the shell that keeps the chrome, which is woken to hear it.
    static void run_engine(std::shared_ptr<Engine> const self, EngineSetup setup);

    // What a page said, in short: what decides whether it is worth waking
    // the shell to hear it again.
    std::string said_in_short(Said const& said) const;

    // The shell hears what its tabs' pages have said since it last did, and
    // lets go of the engines whose threads have ended.
    void hear_pages();

    // An engine's thread is told to end, and ends when its page's turn does:
    // a script that is running is stopped at its next look (should_stop).
    void stop_engine(std::shared_ptr<Engine> const& engine);

    // Every engine's thread ended and waited for: the shell is going, and
    // what the pages share is its.
    void end_engines();

    ~Impl();

    // The same for the tab in front, with the page's place in the window:
    // the job is given the window point (0, 0) of the page's own.
    void ask_front(std::function<void(Browser&)> const& job);
    void ask_front_now(std::function<void(Browser&)> const& job);

    // What the page at a window point is asked about is asked at the point
    // of its own frame: the window's, less where the page begins.
    std::pair<int, int> to_page(int x, int y) const;

    // An engine's page asks its shell for something only the shell can do —
    // a tab opened, a theme put on — which is done when the shell next takes
    // a step of loading, as a window a page asks for always was.
    void ask_shell(asks::PageAsk const& ask);
    // The same from a page that may itself be the shell's (where the tabs'
    // pages are not in engines): asked either way, and done in a turn of
    // the shell's own, never inside the script that asked.
    void ask_of_shell(asks::PageAsk const& ask) { ask_shell(ask); }
    // In the shell: `engine` is the asking page's, null for a page of the
    // shell's own.
    void hear_ask(std::size_t tab, std::shared_ptr<Engine> const& engine, Engine::Heard const& heard);
    // The tab shows one of the browser's own pages: about:settings and its
    // like, and not about:blank, which is any page's to write in.
    static bool shows_own_page(Tab const& tab);
    news::ThemePresets theme_presets_told() const;
    static std::vector<Browser::ThemePreset> presets_of(news::ThemePresets told);
    static std::vector<Browser::Container> containers_of(news::Containers told);
    news::Containers containers_told() const;
    bool do_own_requests();

    // The shell does the oldest thing its tabs' pages have asked of it;
    // false when there is none.
    bool do_page_request();

    bool page_requests_waiting() const;

    // Each page is told whether it is the one shown, when that has changed:
    // the tab in front's is, and draws itself again for having been away.
    void tell_shown();

    // What the shell has to say of a tab, in the words at its page's foot —
    // which a page in an engine draws, and so is told.
    void say_status(Tab& tab, std::string words);

    // Every tab's page is told: a theme, a setting the pages keep a copy of.
    // By message, where it is made of plain values; the jobs that are left
    // hand over something of the window's own, and are to go.
    void tell_pages(news::PageNews const& news);
    // The one page. `a_move`: as `ask` has it.
    void tell_page(Tab& tab, news::PageNews const& news, bool a_move = false);
    // In the page: whether `url` is another kind's to show, and the window
    // asked to go on from here with an engine that does.
    bool is_elsewhere(net::Url const& url) const;
    bool is_elsewhere(HistoryEntry const& entry) const;
    // Whether the web's pages change engine with their site.
    static bool sites_apart();
    // The load's document is another site's (net::FetchResult::handed), and
    // the tab goes there with it.
    void go_to_other_site(Tab& tab, Pending const& load, net::Url const& url, std::uint64_t handed, bool over_http);
    void go_elsewhere(std::optional<news::Load> load, int steps, std::optional<asks::GoElsewhere::Warning> warning = std::nullopt);
    void show_warning(Tab& tab, net::Url const& url, asks::GoElsewhere asked);
    bool warned_by_window(Tab& tab, Pending const& load, net::Url const& url, asks::GoElsewhere::Warning warning);
    static bool is_certificate_failure(std::string_view error);
    static bool shows_a_file(net::Url const& url);
    void may_show(Tab& tab, net::Url const& url);
    static bool may_name(Engine const& engine, net::Url const& url);
    bool plain_http_allowed(std::string const& host) const;
    // In the window: what comes of that, and a tab's engine changed for one of
    // the kind, if it is not.
    void hear_elsewhere(Tab& tab, asks::GoElsewhere asked);
    // `keep`: the page there is kept until the one that comes has arrived.
    void change_engine(Tab& tab, PageKind kind, bool keep = false, std::string const& site = {});
    // After each word of the page on its way: whether it has arrived.
    void settle_left(Tab& tab);
    void show_picture_in(Engine const* engine);
    bool may_come_back(Tab const& tab) const;
    void come_back(Tab& tab);
    static std::string theme_words(std::string const& name);
    void keep_bookmark_icon(HistoryEntry const& entry, Bitmap const& icon);
    // The page in front, behind a clipboard read that is out (ask_front), or
    // not waiting for one.
    void tell_front(news::PageNews const& news);
    void tell_front_now(news::PageNews const& news);
    void hear_act(news::Act::What what); // in the page
    void hear_injection(news::Inject told); // in the page
    void send_injection(Tab& tab, Injection const& injection);
    static void await_reply(Tab& tab, std::uint64_t to, std::uint64_t reply); // from a page that has a process
    static news::HeldKeys held_keys(platform::Modifiers const& keys) { return { keys.ctrl, keys.shift, keys.alt }; }
    static news::KeyPressed key_told(KeyEvent const& key);
    static std::optional<news::Clipboard> clipboard_shown(std::optional<platform::ClipboardContent> const& content);
    static news::Sender sender_told(SentBy const& by) { return { by.address, by.opaque, by.referrer }; }
    void tell_pages(std::function<void(Browser&)> const& job);
    void tell_left(Tab::Left const& left, std::function<void(Browser&)> const& job);
    void tell_left(Tab::Left const& left, std::shared_ptr<std::vector<std::uint8_t> const> const& news);
    void tell_theme_presets();
    void tell_containers();
    void tell_proxy_words();
    void hear_news(Browser& page, std::vector<std::uint8_t> const& bytes); // in the page

    // A tab's history with its pages' bytes, which only the engine holds:
    // what a closed tab keeps and a copied tab starts with.
    std::vector<HistoryEntry> history_with_pages(Tab& tab);

    // An engine that is going leaves what it counted with the shell.
    // The page of an engine that ends hears that it goes, with half a
    // second at most to do what it does then.
    void unload_page();
    std::chrono::steady_clock::time_point leaving_until {};

    void retire(Tab& tab);

    // The page in front, on a thread of its own, is told the room it has
    // when the window's size or scale — or the chrome's height — has changed
    // and nothing else has been asked of it since.
    void tell_room();

    static void add_page_profile(Profile& sum, Profile const& page);

    // What the shell and its tabs' pages have done between them.
    Profile const& whole_profile() const;

    // The tab a whole shell does its front-tab work for: the tab in front —
    // and none in an engine whose page is not the one shown.
    Tab* shown_tab() { return engine_self && !page_shown ? nullptr : active_tab(); }
    Tab const* shown_tab() const { return engine_self && !page_shown ? nullptr : active_tab(); }

    // --- Tabs and history -----------------------------------------------------

    Tab* active_tab() { return tabs.empty() ? nullptr : &tabs[std::min(active, tabs.size() - 1)]; }
    Tab const* active_tab() const
    {
        return tabs.empty() ? nullptr : &tabs[std::min(active, tabs.size() - 1)];
    }

    static HistoryEntry blank_entry();

    void add_blank_tab(std::string container = {});

    // A tab put into the strip at a place, in front or behind the one that
    // is. Whatever names a tab by where it stands — a load under way, the
    // tab in front — moves along with the tabs pushed right. Returns where
    // it stands.
    std::size_t insert_tab(std::size_t position, Tab tab, bool to_front);

    // --- Private tabs -----------------------------------------------------------
    //
    // A private tab is a tab in a container of its own that the reader
    // cannot name (private_container_name): its cookies, what its sites
    // store and what it caches are kept in memory, apart from every other
    // tab's, its pages go into no history, it is no part of the session and
    // closed it is gone. The private tabs share that container, as the
    // private windows of other browsers share one session; when the last of
    // them closes, everything in it is let go of.

    static bool is_private(std::string_view container) { return container == private_container_name; }

    bool any_private_tab() const
    {
        return std::any_of(tabs.begin(), tabs.end(), [](Tab const& tab) { return is_private(tab.container); });
    }

    // Ctrl+Shift+N, as in most browsers: a private tab, on the page that
    // says what one is.
    void new_private_tab();

    void open_link_privately(net::Url const& url);

    // The last private tab has closed: what the private tabs kept is let
    // go of — their cookies and cache (the loader's), what their sites
    // stored, and their downloads' places on the list (the files stay).
    void end_private_session_if_over();

    // --- Containers -----------------------------------------------------------

    Browser::Container const* container_named(std::string_view name) const;

    Browser::Container const* container_numbered(std::uint32_t id) const;

    // What a container is called on screen, by the name its tabs carry.
    std::string container_title(std::string_view name) const;

    // Gives the containers that have no number one, each a number no
    // container here has had.
    void number_containers(std::vector<Browser::Container>& list);

    // The name a new container's data is filed under: its title where no
    // container is filed under that, else the title with a count after it.
    static std::string fresh_container_name(std::vector<Browser::Container> const& list, std::string_view title);

    // The store extensions' cookie calls go through is told which
    // containers there are, by number.
    void tell_store_of_containers();

    // The container after the active tab's, in the order offered; after
    // the last comes the default.
    std::string next_container() const;

    // --- Storage ----------------------------------------------------------------

    static std::string storage_key(std::string_view container, std::string_view origin)
    {
        return std::string(container) + "\n" + std::string(origin);
    }

    bindings::StorageArea* storage_area(std::string_view container, std::string_view origin);

    // The profile's door (BrowserDoor.cpp). The window's side: what a page
    // asks is answered on the page's own thread.
    std::vector<std::uint8_t> answer_at_door(Engine& engine, std::vector<std::uint8_t> const& bytes);
    // An area was emptied by the reader (under both locks of the areas).
    void area_emptied(std::string const& key, std::uint64_t number);
    // The pages over an area hear what others did to it; false for no news.
    bool tell_area_news();
    // The themes that came are offered and put on; false for none.
    bool take_themes_come();
    // The page's side, each of which a page of the shell's own does to the
    // store itself: a visit and its title, for the reader's history; what the
    // reader has said a site may do; the secret its cameras are named by.
    void visited(std::string const& url, std::string const& title, bool typed);
    void visit_named(std::string const& url, std::string const& title);
    std::optional<bool> site_may(std::string_view permission, std::string const& origin) const;
    std::string capture_secret_of(std::string_view origin);
    // And a question asked there; what document.cookie reads and
    // writes; and its copy of an origin's localStorage.
    door::Answer ask_door(door::Question const& question) const;
    bool requires_https(std::string const& host);
    std::vector<std::string> const& hidden_selectors(Tab const& tab, std::string const& host);
    // An extension's package, offered on the add-ons page: the offer's token and the extension's name.
    std::optional<std::pair<std::uint64_t, std::string>> offer_extension(std::string const& name, std::vector<std::uint8_t> const& bytes);
    std::string document_cookies(std::string const& container, net::Url const& asker, net::Url const* first_party);
    void set_document_cookie(std::string const& container, net::Url const& asker, net::Url const* first_party, std::string_view line);
    bindings::StorageArea* area_copy(std::string const& origin);
    void hear_area_change(news::AreaChanged const& told);

    // A name for a folder that says which origin and container it is for:
    // the origin's letters, digits, '.' and '-' as they are, the rest
    // percent-encoded, and a container's name after a '^'.
    static std::string storage_folder_name(std::string_view container, std::string_view origin);
    // A place in the stores is an origin, and for one in a page of another
    // site "^" and that site after it (bindings::storage_within). Whether it
    // is the site's of this origin: its own, its own inside others, and
    // others' inside it. The same of a folder there.
    static bool is_place_of(std::string_view place, std::string_view origin);
    static bool is_folder_of(std::string_view folder, std::string_view origin);

    std::shared_ptr<idb::Databases> databases_for(std::string_view container, std::string_view origin);
    // The window's side of them, where they are kept.
    std::shared_ptr<idb::Storage> kept_databases(std::string_view container, std::string_view origin);
    std::shared_ptr<fs::Storage> file_storage(std::string_view container, std::string_view origin);
    // The window's side of them: the files, and a page's connection to those
    // of an origin in its own container (asked for on the page's thread).
    std::shared_ptr<fs::KeptStorage> kept_files(std::string_view container, std::string_view origin);
    std::shared_ptr<files::Connection> files_connection(Engine const& engine, std::string_view origin);

    std::string storage_json() const;

    bool restore_storage(std::string_view text);

    std::uint64_t storage_changes() const;

    // The areas that have changed since they were last looked at are taken
    // to have changed now: looked at every turn of the window's loop, which
    // is as near as "clear the last hour" needs it.
    void note_storage_times() const;

    // What sites have stored on this machine and changed at or after a
    // moment — all of it for 0 — is let go of: each site's localStorage,
    // its IndexedDB databases that no page has open, and every tab's
    // sessionStorage. How many sites' stores went.
    std::size_t clear_site_storage(std::int64_t since);

    // With an origin named, only that site's, in every container — the
    // reader's own containers, or with `private_only` the private tabs'
    // alone (a site's page shows, and clears, one or the other). With a
    // container named, everything in that container and nothing else.
    // `areas` is the sites' localStorage, `databases` their IndexedDB.
    std::size_t clear_shared_storage(std::int64_t since, std::string_view only_origin = {}, bool private_only = false,
        std::string_view only_container = {}, bool areas = true, bool databases = true);

    // What a site has stored here, summed over the containers: how many
    // things its localStorage holds and their size, and its IndexedDB
    // databases' files with theirs. (A database kept in memory alone, as in
    // a run with no profile, is counted without a size.)
    struct SiteStorage {
        std::size_t local_items = 0;
        std::size_t local_bytes = 0;
        std::size_t databases = 0;
        std::uint64_t database_bytes = 0;
        bool any() const { return local_items > 0 || databases > 0; }
    };
    // The reader's own containers' — or, with `private_view`, the private
    // tabs' alone, which keep nothing on disk.
    SiteStorage site_storage(std::string_view origin, bool private_view = false);

    // The origins that have something stored here, each once.
    std::vector<std::string> storing_origins();

    // Every tab's sessionStorage is emptied: each page's own to do.
    void clear_session_storage();

    // --- Sessions -------------------------------------------------------------

    static std::string json_quoted(std::string_view text);

    std::string session_json() const;

    // The tabs a session describes, or none when the text is not one. An
    // entry comes back unloaded — its page fetched again when shown — but
    // for about:blank, which is nothing to fetch.
    // `list` names which of the session's lists: its open tabs, or the ones
    // closed last, whose places in the strip go to `positions`.
    static std::vector<Tab> tabs_of_session(JsonValue const& session, std::string_view list = "tabs",
        std::vector<std::size_t>* positions = nullptr);

    bool restore_session(std::string_view text);

    // A tab whose current entry a session restored fetches its page the
    // first time the tab is shown: queued like a navigation, replacing the
    // entry, its scroll position kept.
    void ensure_loaded(std::size_t index);

    std::string display_url(HistoryEntry const& entry) const;

    std::string tab_title(Tab const& tab) const;

    void sync_address();

    // --- The address bar's own text ------------------------------------------------
    //
    // A line of text with a selection, edited as a field is in any program:
    // typing takes the selection's place, Shift with the arrows, Home and
    // End extends it, Ctrl with the arrows moves by words and with Backspace
    // and Delete takes a word, a press puts the caret where it lands and a
    // drag selects from there, a second press takes the word and a third
    // the line, and Ctrl+Z and Ctrl+Y go back and forth through the edits.

    std::pair<std::size_t, std::size_t> address_range() const;
    bool address_selected() const { return address_range().first != address_range().second; }
    bool address_all_selected() const { return !address.empty() && address_range() == std::make_pair(std::size_t { 0 }, address.size()); }
    void address_select_all();

    // What the field holds is kept before an edit, for Ctrl+Z.
    void address_remember();

    // [from, to) gives way to `with`, and the caret stands after it.
    // `typed`: a letter typed, which with the letters typed just before it
    // is one step for Ctrl+Z, as a run of typing is in any field.
    void address_replace(std::size_t from, std::size_t to, std::string_view with, bool typed = false);

    bool address_undo(bool again);

    // One place back or on from a place in the field: a character, or with
    // `word` to where a word begins or ends (ui/FieldEdit.h).
    std::size_t address_step(std::size_t at, bool forward, bool word) const;

    void address_move(std::size_t to, bool extend);

    // The place in the field nearest a window x: between the two characters
    // whose edges it lies between, whichever is nearer.
    std::size_t address_place_at(int x) const;

    // A press on the field that already has the keyboard: the caret goes
    // there, a second press in the same place takes the word, a third the
    // whole line; held, the pointer's moves select from it.
    void press_in_address(int x, bool extend);

    // A key while the question bar has the keyboard: the arrows and Tab go
    // from answer to answer, Enter or Space gives the one it is on, Escape
    // closes the bar unanswered (as its close button does); nothing reaches
    // the page meanwhile.
    void question_key(platform::KeyEvent const& key);

    // Whether a key is the question's: the one that goes to it, and any
    // while it has the keyboard.
    bool question_takes(platform::KeyEvent const& key);

    // Whether the bar under the toolbar asks something: an extension's
    // question whatever tab is in front, and else that tab's page's.
    bool question_showing() const;

    // The reader's answer to it: yes, no, or (the bar closed) neither. An
    // extension is told no for both of the last two; it may ask again.
    void answer_question(std::optional<bool> answer);

    // The second answer's label. A site that is refused stays blocked; an
    // extension is refused this once.
    std::string_view refusal_label() const { return access_asks.empty() ? "Block" : "Deny"; }

    // What an extension would be let do, a line each, broken where the
    // window is too narrow: all of it is to be read before it is granted.
    std::vector<std::u32string> access_lines() const;
    int access_line_height() const { return static_cast<int>(theme.font_size * 1.5f + 0.5f); }

    void focus_address(bool select_everything);

    void blur_address();

    // --- Notifications ---------------------------------------------------------
    //
    // What the reader has said of a site's notifications is the shell's to
    // keep and each page's to read: a copy, told again whenever it changes.
    // A page asks; the shell puts the question in a bar under the toolbar
    // of the tab that asked, for as long as that tab stays on the site; the
    // answer is kept and told to the page. A notification a page shows goes
    // to the desktop through the shell — which looks at the site's
    // permission itself, whatever the page's copy said — and what the
    // desktop says of it comes back to the page that made it.

    // The site a page's notifications belong to: its origin.
    static std::string notification_site(net::Url const& url)
    {
        return url.scheme == "file" ? std::string("file://") : url.serialize_origin();
    }

    // The site as the reader is shown it: its host, without the scheme.
    static std::string site_shown(std::string const& site);

    // What the reader has said of `site`, as a page reads it.
    std::string notification_state(std::string const& site) const;

    // The question of a tab's for a camera or a microphone: the first whose
    // page is still there to be answered. Null when it asks none.
    CaptureQuestion const* capture_question(Tab const& tab) const;
    void ask_about_capture(dom::Document const* document, CaptureQuestion question);
    void show_capture_question(std::size_t tab, CaptureQuestion question);
    void tell_gone_capture_questions(); // in a page: those whose document is gone
    // Allowed or blocked, which is kept for the site (not for a screen, nor
    // from a private tab), or neither: the bar closed.
    void answer_capture_question(std::size_t tab, std::optional<bool> allowed);
    // What the site's rules say to the question by now, if they do.
    std::optional<bool> capture_answer_known(CaptureQuestion const& question) const;
    // The reader has said something new of a site's cameras or microphones:
    // the questions that settles are answered, and every page hears.
    void capture_rules_changed();
    void hear_capture();
    void stop_recording(Tab& tab);
    // " wants to use your camera and microphone", or said shorter.
    static std::string capture_words(bindings::CaptureAsk const& ask, bool briefly);
    static std::string recording_words(bindings::CaptureUse const& use);

    // The question a tab is asking: its page asked, and the tab is still
    // on that site. Null when it asks none.
    std::string const* notification_question(Tab const& tab) const;

    // A page asks the reader, for its site.
    void ask_about_notifications(dom::Document const* document, std::string const& site);

    void show_notification_question(std::size_t tab, std::string const& site);

    // The reader's answer to the question tab `tab` asks: allowed, blocked,
    // or — the bar closed — neither, and the page may ask again.
    void answer_notification_question(std::size_t tab, std::optional<bool> allowed);

    // The reader changes their mind in the menu: a site allowed, blocked,
    // or — neither — forgotten, so that it may ask again. A site no longer
    // allowed has its notices taken down.
    void set_notification_site(std::string const& site, std::optional<bool> allowed);

    // Each page's copy of what the reader has said, told again.
    void tell_notification_sites();
    // What a page is told of those, and of the zoom levels: its own site's,
    // where each site has pages of its own. And it is told them anew when it
    // has become a site's.
    std::map<std::string, bool> notifications_of(Engine const& engine) const;
    std::map<std::string, int> zooms_of(Engine const& engine) const;
    void tell_of_its_site(Tab& tab);

    void answer_page(Tab& tab, std::string const& site, std::string const& state);

    // The page's side of the answer: the document that asked hears it, if
    // it is still the one there.
    void notification_answered(Tab& tab, std::string const& site, std::string const& state);

    // A page shows a notification: named by the page, shown by the shell.
    std::uint64_t show_notice(dom::Document const* document, std::string const& site, bindings::NotificationRequest const& request);

    void show_notice_for(std::size_t tab, std::uint64_t page_id, std::string const& site, bindings::NotificationRequest const& request);

    // A page's picture for a notice, at no more than the notifier's size.
    static std::shared_ptr<Bitmap const> notice_picture(std::vector<std::uint8_t> const& bytes);

    ShownNotice notice_owner(Tab const& tab, std::uint64_t page_id, std::string const& site, std::string const& tag) const;

    // The notices whose pictures have come (or failed) go up, if their tab
    // is still on their site; those whose tab is gone are dropped.
    bool show_waiting_notices();

    // The notice goes to the desktop: the shell's word on its site is
    // asked again, as the moments its picture took may have changed it.
    void put_notice_up(std::size_t tab, std::uint64_t page_id, std::string const& site, bindings::NotificationRequest const& request,
        std::shared_ptr<Bitmap const> picture);

    Tab* tab_of_notice(ShownNotice const& shown);

    // What became of a notice, told to the page that made it; a press
    // comes with the desktop's leave for the window to come forward.
    void tell_page_of_notice(Tab& tab, std::uint64_t page_id, std::string const& type, std::string token = {});

    // The page hears; a press it did not cancel brings its tab to the front
    // and the window with it (the Notifications Standard's "activate", as
    // Firefox does it): the page's own `click` handler may keep the reader
    // where they are with preventDefault().
    void notice_event(Tab& tab, std::uint64_t page_id, std::string const& type, std::string const& token);

    void bring_forward(std::size_t tab, std::string const& token);

    // A page takes its notification down.
    void close_notice(dom::Document const* document, std::uint64_t page_id);

    void close_notice_for(std::size_t tab, std::uint64_t page_id);

    // The shell hears the notifier: whether it is there, and what became
    // of the notices; and tidies the questions and notices of tabs that
    // have moved on. True when something was heard.
    bool hear_notifier();

    // --- Chrome geometry -------------------------------------------------------

    ChromeLayout layout_chrome() const;

    int max_scroll(Tab const& tab) const;

    void set_scroll(Tab& tab, int y);


    // Puts the reader's scrolling on the fragments — each box's own, then
    // the page's, then whatever sticks — so that everything reading the
    // tree, the painter included, sees the coordinates the content is
    // drawn at. After every change to any of them.
    void settle_scrolls(Tab& tab);

    // --- Boxes that scroll ---------------------------------------------------------

    // The scrollport of a box that scrolls: its padding box, where its
    // content shows and where its bars are drawn.
    static bool in_scrollport(layout::Fragment const& box, float px, float py);

    // A box a reader can move by hand: `hidden` clips and can be scrolled
    // by a script, but gives a reader no way in at all.
    static bool reader_can_scroll(layout::Fragment const& box);

    // How a box takes one push of the wheel: down the page when it has room
    // there, across it when that is the only way it can move — a wide table
    // or a strip of cards under a plain wheel, which is what a reader gets
    // everywhere else. Absent when the box has no room either way, and the
    // push then belongs to the box around it.
    static std::optional<layout::ScrollOffset> wheel_delta(
        layout::Fragment const& box, float delta, layout::ScrollOffsets const& at);

    // The box a wheel over this page point should move: the innermost one
    // whose scrollport holds the point and that has room left to take it. A
    // box with none passes the notch on to the box around it, and the page
    // answers when none of them can — the chaining every browser does.
    // One whose overscroll-behavior keeps the push (css-overscroll-behavior-1)
    // sets `held`: nothing around it moves either.
    static bool holds_push(layout::Fragment const& box);

    static layout::Fragment const* scroller_at(
        layout::Fragment const& box, float px, float py, float delta, layout::ScrollOffsets const& at, bool& held);

    // Moves one box's content, and the fragments with it. False when the
    // box had no room to move that way, so the reader's push passes on.
    bool scroll_box_to(Tab& tab, layout::Fragment const& box, layout::ScrollOffset want);

    bool scroll_box_by(Tab& tab, layout::Fragment const& box, float dx, float dy);

    // The box the keyboard moves, when it is still on the page and still
    // has somewhere to go.
    layout::Fragment const* keyboard_scroller(Tab const& tab) const;

    // The innermost box that scrolls whose scrollport holds a page point,
    // whether or not it has room left to move.
    static layout::Fragment const* scrollport_at(layout::Fragment const& box, float px, float py);

    // The boxes that scroll between a rectangle of the page and the root,
    // outermost first: what has to move for that rectangle to be in sight.
    // `found` is set when the walk reached the fragment asked for.
    static bool scroll_chain(layout::Fragment const& box, layout::Fragment const* target,
        layout::TextRun const* run, std::vector<layout::Fragment const*>& chain);

    // Moves every box that scrolls around a rectangle of the page until the
    // rectangle is inside each of their scrollports, outermost first — an
    // inner box travels with the outer one, so its own numbers are only
    // settled once the outer one has stopped. What the page itself has to
    // do is left to the caller: the rectangle's coordinates are live and
    // have moved by the time this returns.
    void reveal_within_boxes(Tab& tab, std::vector<layout::Fragment const*> const& chain,
        std::function<Rect()> const& where);

    // A scrollbar under a page point: which box's, which axis, and whether
    // the pointer took hold of the thumb or of the track beside it.
    struct BarHit {
        layout::Fragment const* box = nullptr;
        bool vertical = true;
        bool on_thumb = false;
        float grab = 0; // how far into the thumb the pointer took hold
    };

    static std::optional<BarHit> bar_at(layout::Fragment const& box, float px, float py,
        layout::ScrollOffsets const& at);

    // The pointer has the thumb: where along the track it now stands is
    // where the content stands along its own range.
    void drag_bar_to(Tab& tab, layout::Fragment const& box, bool vertical, float grab, float px,
        float py);

    // A click beside the thumb moves by a scrollport at a time, the way it
    // does everywhere: towards the pointer.
    void page_bar(Tab& tab, BarHit const& hit);

    // --- Rendering a history entry ------------------------------------------------

    // What media queries see: the content area.
    css::MediaContext media_context(Tab const& tab);

    // Device px to the CSS px a page's script sees, and back: by the
    // display's scale and the zoom the reader has its site at.
    float to_css_px(Tab const& tab, float device_px) const { return device_px / page_scale(tab); }
    int to_device_px(Tab const& tab, double css_px) const
    {
        return static_cast<int>(std::lround(css_px * static_cast<double>(page_scale(tab))));
    }

    // --- Zoom ------------------------------------------------------------------------
    //
    // A page is laid out and drawn at the display's scale times the zoom the
    // reader has its site at: the whole page larger or smaller, its window
    // narrower or wider in CSS px, as Ctrl with plus and minus does it in
    // every browser. The chrome is not zoomed. The level is the site's, kept
    // by host, so every tab on the site wears it and the next visit does.

    // The levels offered, in percent: the steps other browsers offer too.
    static constexpr int zoom_steps[] = { 25, 33, 50, 67, 75, 80, 90, 100, 110, 125, 150, 175, 200, 250, 300, 400, 500 };

    // What a page's level is kept under: its host; for an address without
    // one, an internal page by its own name and anything else by its scheme.
    static std::string zoom_key(HistoryEntry const& entry);

    int zoom_percent(Tab const& tab) const;

    float page_scale(Tab const& tab) const { return scale * static_cast<float>(zoom_percent(tab)) / 100.0f; }
    std::string zoom_label(Tab const& tab) const { return std::to_string(zoom_percent(tab)) + "%"; }

    // The site of the tab in front is given a level: remembered unless it is
    // the level every site has anyway, and every page of the site laid out
    // again at it the next time it is looked at (ensure_fresh).
    void set_zoom(int percent);
    void set_zoom_of(Tab& zoomed, int percent);

    // One step up or down from the level the site is at; 0 puts it back.
    // Asked in a page's engine — a chord or a wheel its page let pass — it
    // is the shell's to do, which keeps the levels.
    void step_zoom(int direction);

    // The levels as the profile keeps them (zoom.json), and read back.
    std::string zoom_json() const;

    bool restore_zoom(std::string_view json);

    // Styles depend on the viewport through media queries: computed when a
    // page arrives and again when the content area changes size.
    // The styles, computed again. `for_the_viewport` says the viewport is all
    // that has changed since they were last computed — the window changed
    // size, the document did not: then the sheets are read again only when a
    // breakpoint was crossed (a condition of theirs comes to something else
    // at the new size), and the styles are computed again only when they can
    // differ — a breakpoint crossed, or a length of theirs taken against the
    // viewport. Between breakpoints, for a page with no such length, a new
    // size costs a layout and nothing else.
    // What a restyle changed, stamped for the kept bands of the page.
    static void note_paint_changes(Tab& tab, css::RestyleOutcome const& outcome);

    std::optional<css::RestyleOutcome> restyle(Tab& tab, bool for_the_viewport = false);

    // Fetches for a tab's frames through the loader, with the page as first
    // party: a frame's document, an object's or an embed's whatever its
    // status, which goes with it, as a tab shows a server's error page, and
    // anything else only when it arrived.
    // Who asks for a frame's document: the frame.
    net::RequestOwner owner_for_frame(Tab& tab, dom::Element const& iframe);

    // And of what the document shown in it asks for.
    net::RequestOwner owner_inside_frame(Tab& tab, dom::Element const& iframe);

    // What a form sends, where it can be sent: a body goes to a web address
    // or to a page of an extension's. One posted to anything else — a data:
    // address, a file — goes there as a link would, its data left behind.
    static std::optional<PostedForm> posted_to(net::Url const& target, std::shared_ptr<net::PostedForm const> const& post)
    {
        return post && (is_web_scheme(target.scheme) || ext::is_extension_scheme(target.scheme)) ? std::optional<PostedForm>(*post) : std::nullopt;
    }

    // (With `posted`, the document is asked for with a form's data: only for
    // as long as the form is there.)
    // What a frame's document being a file to save comes to: it is shown as
    // nothing where the frame is only drawn, and for a frame of a live page
    // it is saved, unless a sandbox forbids it.
    enum class FrameFiles : std::uint8_t { Shown, Saved, Refused };
    FrameFetcher frame_fetcher(Tab& tab, PostedForm const* posted = nullptr, FrameFiles files = FrameFiles::Shown);

    void relayout(Tab& tab);

    // --- Frames the reader is inside ----------------------------------------------

    // A live frame's view by its container, at any depth of the frames drawn.
    static FrameView* view_in(DrawnFrames const& frames, dom::Element const* container);
    static FrameView* view_of(Tab const& tab, dom::Element const* container) { return view_in(tab.frames, container); }
    static std::shared_ptr<FrameView> shared_view_in(DrawnFrames const& frames, dom::Element const* container);

    // The container of the frame drawn live whose document this is, at any
    // depth; null for a document that is no frame's here.
    static dom::Element const* frame_holding_in(DrawnFrames const& frames, dom::Document const& document);

    // Marks a frame's picture stale, and every frame's it is inside, since a
    // frame taken from the cache brings its inner frames' pictures with it.
    static bool mark_stale(DrawnFrames& frames, dom::Element const* container);

    // The realm whose document an element is in: a frame's, else the page's.
    bindings::Realm* realm_for(Tab& tab, dom::Element const& element);

    // One frame on the way down from the page to a point or a container:
    // its view, its fragment in the tree above, the map its picture is kept
    // in, and — when found by a point — the point in its document.
    struct FrameStep {
        FrameView* view = nullptr;
        layout::Fragment* fragment = nullptr;
        dom::Element const* container = nullptr;
        DrawnFrames* holder = nullptr;
        float x = 0;
        float y = 0;
    };

    static layout::Fragment* fragment_for_mut(layout::Fragment& fragment, dom::Element const* target);

    // The innermost frame drawn live whose box holds a point of a tree.
    static layout::Fragment* frame_fragment_at(layout::Fragment& fragment, DrawnFrames const& frames, float px, float py);

    // The live frames under a point of a tree, outermost first, the point
    // carried into each one's document.
    static void frames_under(layout::Fragment& root, DrawnFrames& frames, float px, float py, std::vector<FrameStep>& chain);

    // The live frames under a page point, outermost first; empty over the
    // page itself.
    static std::vector<FrameStep> frames_at(Tab& tab, float px, float py);

    static bool frames_to_in(layout::Fragment& root, DrawnFrames& frames, dom::Element const* container,
        std::vector<FrameStep>& chain);

    // The live frames down to a container, outermost first; empty when it
    // is not drawn live.
    static std::vector<FrameStep> frames_to(Tab& tab, dom::Element const* container);

    // Where a chain's innermost document has its origin, in page
    // coordinates: a point in that document is the page point less this.
    static std::pair<float, float> origin_of(std::vector<FrameStep> const& chain);

    // Paints a chain's frames again from their views, innermost first, each
    // into its fragment and its keeper, so the page shows the change without
    // a layout; the selection's bands go onto the frame that holds it.
    void repaint_frames(Tab& tab, std::vector<FrameStep> const& chain);

    // Moves a chain's innermost document down its frame; true when it moved.
    bool scroll_frame_to(Tab& tab, std::vector<FrameStep> const& chain, int y);
    // The reader's wheel and keys, which a frame's document may have asked
    // not to be moved by.
    bool scroll_frame_by(Tab& tab, std::vector<FrameStep> const& chain, int dy);

    // Moves a box inside a chain's innermost document; true when it moved.
    bool scroll_frame_box_by(Tab& tab, std::vector<FrameStep> const& chain, layout::Fragment const& box, float dx, float dy);

    // Navigates a window of the tab — a frame's, else the page's — as the
    // document would navigate itself.
    void navigate_document(Tab& tab, dom::Document const& document, net::Url const& url);

    // The view of the frame a link's target names, at any depth; null when
    // no frame drawn live has that name.
    static FrameView* view_named(DrawnFrames const& frames, std::string const& name);

    // The link under the pointer, followed: in this tab, or, from inside a
    // frame, where its target says — the frame itself, the frame around it,
    // the page, a frame by name, or a new tab.
    // A link followed — the one under the pointer, or one the keyboard
    // activated — from the document in `link_frame`'s frame (null: the page).
    void follow_link_to(net::Url const url, std::string const target, dom::Element const* link_frame, std::optional<std::string> referrer = std::nullopt);

    // --- Scripts ---------------------------------------------------------------------

    static double wall_ms();

    double script_now() const { return clock ? clock() : wall_ms(); }

    // The tab a document belongs to. Tabs move when the vector grows, so a
    // hook keeps the document and looks its tab up each time.
    Tab* tab_of(dom::Document const* document);
    std::function<std::pair<std::int64_t, std::string>(dom::Element const*)> frame_of_document(dom::Document const* page);

    // The page in front has an element shown full screen.
    bool page_fullscreen() const;

    // The reader leaves the page's full screen (Esc, another tab): the
    // page's element is let go and told, and its hook brings the chrome and
    // the window back — here, if the page is gone or did not answer.
    void leave_fullscreen();

    std::size_t index_of(Tab const& tab) const { return static_cast<std::size_t>(&tab - tabs.data()); }

    // --- A media element's own controls (layout/MediaControls.h) ---------------------

    // The media elements laid out with their controls: what each turn asks
    // the page about (gathered with the runs, after each layout).
    static void gather_media_controls(layout::Fragment const& fragment, std::vector<dom::Element const*>& out);

    // The controls' box under a page point, and whose it is.
    struct MediaControlsAt {
        dom::Element const* element = nullptr;
        layout::Fragment::MediaControlsBox box;
    };
    static void find_media_controls(layout::Fragment const& fragment, float px, float py, std::optional<MediaControlsAt>& out);
    std::optional<MediaControlsAt> media_controls_at(Tab const& tab, float px, float py) const;
    std::optional<MediaControlsAt> media_controls_of(Tab const& tab, dom::Element const* element) const;

    static constexpr double media_bar_linger_ms = 2500; // a playing video's bar, after the pointer last moved over it

    std::shared_ptr<layout::MediaControlsView>& media_view(Tab& tab, dom::Element const* element)
    {
        return tab.controls.media[element];
    }

    // Each turn: what every element's controls show, from the page; a view
    // made for an element is laid out (its boxes held the look of one never
    // played), a change the reader can see is painted.
    void update_media_controls(Tab& tab);

    // A press on an element's controls: what it does, before anything else
    // the shell would do with it. True when the controls took it.
    bool press_media_controls(Tab& tab, float px, float py);

    // The timeline or the volume held and moved: it follows the pointer
    // along its own line, wherever the pointer goes.
    void drag_media_controls(Tab& tab, float px);

    void release_media_controls(Tab& tab);

    // The pointer over a page: which part of which controls it is over —
    // what lights up, and a video's bar brought up for a while.
    void hover_media_controls(Tab& tab, std::optional<std::pair<float, float>> point);

    // Keys on a focused media element with controls, which the page's
    // keydown left alone: as Firefox takes them — space and k play and
    // pause, the arrows seek by five seconds and step the volume, m mutes,
    // f goes full screen, Home and End go to either end.
    bool media_key(Tab& tab, dom::Element const* focused, KeyEvent const& key);

    // The pictures the page's video elements show now: a new bitmap (the
    // first, or a new size) is laid out; a new frame written into the same
    // one is painted. A video that no longer shows one leaves the layout.
    void take_video_frames(Tab& tab);

    // A tab that is not the one shown still says what its page is called:
    // the title is read again when the page's scripts have changed the tree
    // since it last was — and nothing else of the page is brought up to date
    // until the tab is shown.
    void keep_title(Tab& tab);

    // What moved since the page was last styled reaches its boxes only
    // through the styles — its animations' steps, attributes layout does not
    // read — at the size it was laid out for: the styles are
    // brought up to date, and when what changed is only painted the boxes
    // as laid out take it (layout::restyle_in_place) — a spinner's turn
    // costs its restyle and a paint, not a layout of the page. Otherwise
    // the page is refreshed the whole way (refresh_page: a new background
    // picture is fetched there). False when anything else changed, or the
    // boxes could not take the change.
    bool restyle_alone(Tab& tab);

    // A wheel step sent to the page in front, numbered, and shown at once
    // by moving the page's last picture (scrolled_to), not when the page's
    // thread gets to it.
    // Where the wheel steps sent take a box of the page in front that the
    // window scrolls itself: where the page had it, moved by the steps the
    // page has not taken, each within how far the box goes — as the page
    // will apply them.
    int inner_scrolled_to(ShownScroller const& scroller) const;

    // The box of the page in front that a wheel at this point of the page's
    // part of the window moves, when the window scrolls it itself and it
    // has room left that way: as the page chooses (the box under the point
    // that can take the push; else the page).
    // `pages_own`: the box under the point has no room left down the page
    // but has across it, and the page will move it that way — a step that
    // is neither this window's to show nor the page's own to scroll by.
    ShownScroller const* inner_scroller_at(int px, int py, int delta, bool& pages_own) const;

    std::uint64_t note_wheel(int delta, int px = -1, int py = -1);

    // Whether the window may move the page in front for a wheel at this
    // point of it (the page's part of the window) before the page has heard
    // it: not over a wheel listener that may cancel it or a box that would
    // take it itself — those the page decides, and the window shows what it
    // did once its picture comes.
    bool may_scroll_ahead(int px, int py) const;

    // Where the wheel steps sent take the page in front: where its picture
    // stood, moved by the steps it had not taken, within how far it goes.
    std::optional<int> wheel_target() const;

    double glide_at(double now) const;

    // The glide's next frame, while it runs.
    bool advance_glide();

    // Where the window shows the page in front while the page has not yet
    // taken every wheel step sent it: where its picture stood, moved by the
    // steps after those, within how far it can go. None when that is where
    // the page's own picture stands.
    std::optional<int> scrolled_to() const;

    // An extension's background is never drawn, so nothing asks for its
    // styles; the sheets its scripts add are loaded all the same, and their
    // elements hear of it.
    void load_unseen_sheets(Tab& tab);

    // Styles and layout are brought up to date with what scripts changed
    // since they were last computed. Called before anything reads them.
    void ensure_fresh(Tab& tab);

    // --- Accessibility (ui/PageAccessibility.h) ------------------------------------
    //
    // What an assistive tool asks of a page, as the reader's own input does
    // it: collected while the tree serves the tool's queries, and done once
    // the tree is let go of, since an action may navigate (which ends the
    // tree) or open a tab (which moves the tabs).
    struct AccessibilityAction {
        enum class Kind : std::uint8_t { Click, Focus, SetValue, ScrollIntoView, SetSelection } kind = Kind::Click;
        dom::Element* element = nullptr;
        std::string value;
        std::uint32_t start = 0;
        std::uint32_t end = 0;
    };
    struct AccessibilitySink final : a11y::ActionSink {
        std::vector<AccessibilityAction>* into = nullptr;
        void click(dom::Element& e) override { into->push_back({ AccessibilityAction::Kind::Click, &e, {}, 0, 0 }); }
        void focus(dom::Element& e) override { into->push_back({ AccessibilityAction::Kind::Focus, &e, {}, 0, 0 }); }
        void set_value(dom::Element& e, std::string const& value) override
        {
            into->push_back({ AccessibilityAction::Kind::SetValue, &e, value, 0, 0 });
        }
        void scroll_into_view(dom::Element& e) override { into->push_back({ AccessibilityAction::Kind::ScrollIntoView, &e, {}, 0, 0 }); }
        void set_text_selection(dom::Element& e, std::uint32_t start, std::uint32_t end) override
        {
            into->push_back({ AccessibilityAction::Kind::SetSelection, &e, {}, start, end });
        }
    };

    // Whether the element is in the tab's page still: its document, the
    // shadow trees in it, its frames' documents. Searched for, never
    // dereferenced to find out.
    static bool holds_anywhere(dom::Node const& root, dom::Element const* wanted);
    static bool frames_hold_anywhere(DrawnFrames const& frames, dom::Element const* wanted);

    // Every turn of the thread the pages are on: each tab's tree brought up
    // to date for the bridge while a tool is there (one atomic read while
    // none is), then what the tool asked done. A tab whose styles and
    // layout are behind its scripts (one not shown) keeps the tree it had.
    void serve_accessibility();

    void do_accessibility_action(Tab& tab, AccessibilityAction const& action);

    // Asks the loader for one of a page's resources AHEAD of the page's own
    // asking, so that what a page names is fetched together and not one
    // after another — for a page of the web, and only what its policy would
    // let go as it stands. The page's own request, which follows, claims
    // what came and is still judged by its guard.
    // `policy` is the page's: the tab's own once the page is in it, the one
    // its headers state while it is still on its way. The ticket, for
    // whoever wants to know when it has come; null when nothing was asked.
    std::shared_ptr<net::FetchTicket> ask_ahead(Tab& tab, net::Url const& page_url, net::Url url, net::ResourceKind kind,
        net::ContentSecurityPolicy const* policy, std::string_view nonce = {});

    // The stylesheets and the scripts a document's markup names, asked for
    // before it is parsed (html::scan_for_preloads). A policy the document
    // states in a <meta> is read here as the parser will read it, over the
    // one its headers gave, so what it forbids is never asked for and what
    // it allows is on its way before the parser wants it: a page that
    // states one used to be left alone, and its every script was then
    // fetched on this thread, one after the other, as the parser met them.
    std::vector<std::shared_ptr<net::FetchTicket>> ask_ahead_for_markup(Tab& tab, net::Url const& page_url,
        std::string_view source, net::ContentSecurityPolicy const* policy);

    std::vector<std::shared_ptr<net::FetchTicket>> ask_ahead_for_scan(Tab& tab, net::Url const& page_url,
        html::PreloadScan const& scan, net::ContentSecurityPolicy const* policy);

    // The same while the document is still arriving — the speculative scan
    // every engine runs over the bytes as they come, so that the scripts
    // and stylesheets a page's head names are on their way before its body
    // has come. Each time the body has grown by a step, what has come is
    // decoded and scanned on a thread of its own, up to its last whole tag;
    // what the scan finds is asked for here, under the policy the
    // response's headers state. The loader asks for each address once, so
    // the scan of the whole document after it asks again for nothing.
    static constexpr std::size_t arriving_scan_step = 16 * 1024;

    void scan_arriving(Tab& tab, Navigating& navigating);

    // How many of a page's pictures one pass fetches: the page shows after
    // the first pass, and takes the rest a pass per tick.
    static constexpr std::size_t images_per_pass = 64;

    // The entry a tab shows, when it is a picture opened on its own and the
    // address is that picture's: the page made to show it (an image
    // document) has it already, and nothing is asked for again.
    static HistoryEntry const* own_picture(Tab& tab, net::Url const& url);
    static std::vector<std::uint8_t> own_picture_bytes(PictureOrigins& origins, net::Url const& url, HistoryEntry const& entry);

    // A page's pictures fetched through the loader with the page as first
    // party, under its policy's guard, each noted with where it came from.
    ImageFetcher image_fetcher(Tab& tab);

    // Whether a picture's source can be had without waiting: not while a
    // fetch asked ahead for it is still on its way.
    std::function<bool(net::Url const&)> picture_arrived(Tab& tab);

    // Whether the pictures a page still owes are worth a pass now: some of
    // those on their way have come — taken a batch at a time, a tenth of a
    // second apart, since every pass lays the page out again — or none was
    // asked for ahead, and the pass fetches them itself as it always did.
    static bool pictures_ready(Tab const& tab);

    // The next pass over a page's pictures, for a page shown before all of
    // them were in: the page is laid out again as they arrive.
    void continue_images(Tab& tab);

    // Whether the fonts a page still owes are worth a pass now: all of
    // those on their way have come, or some have and the last pass was a
    // while ago — every pass lays the whole page out again, so they are
    // taken together where they arrive together.
    static bool fonts_ready(Tab const& tab);

    // A font's fetcher that waits for nothing: a font asked for ahead and
    // still on its way is reported as such, and the tab is left owing it.
    css::SheetFetcher font_fetcher_now(Tab& tab, css::SheetFetcher const& fetch_font, bool& owed);

    // A font fetched on the page's behalf, under its policy, the once: what
    // came is kept for the page's later collections, and so is the fact
    // that nothing did.
    std::optional<css::FetchedSheet> fetch_font_bytes(Tab& tab, net::Url const& page_url, net::Url const& url,
        std::string_view nonce = {});

    // What a tab's waiting fonts ask through, made for the document the tab
    // shows: found again by that document when a font is asked for, since a
    // tab's place in the list is not its own for good.
    std::shared_ptr<text::PageFontLoader> const& font_loader_of(Tab& tab);

    // A font the page declared, needed for the first time by its text: asked
    // for on a thread of the loader's, like everything the page fetches. One
    // the cache holds is here within the moment given and is in the text from
    // this layout on, so nothing is seen to swap; one that has to cross the
    // network is not waited for — the text takes the next face it has, and
    // the pass over the page's fonts (continue_fonts) lays the page out in
    // this one when it has come.
    text::PageFontLoad load_font(Tab& tab, text::PageFontWait const& wait);

    // A page's fonts as its sheets declare them: with fonts on demand, the
    // ones its text has asked for taken as they have come and the rest left
    // waiting; without, every one fetched.
    std::vector<text::PageFont> collect_fonts(Tab& tab, css::SheetFetcher const& fetch_font, bool& owed);

    // Every font a page's sheets name, fetched as the sheets are read: how a
    // page's fonts are had with fonts on demand switched off. They are asked
    // for together first — the same choosing with nothing fetched, told that
    // each face's first readable source arrived, so that a face's fallbacks
    // are not asked for as well — and the collecting then finds them
    // arriving together.
    void collect_every_font(Tab& tab, net::Url const& page_url, css::SheetFetcher const& fetch_font);

    // How many of a page's fonts its text can be set in, with how many it
    // declares: what a pass over them compares to tell whether one came, or
    // turned out not to exist.
    static std::pair<std::size_t, std::size_t> fonts_standing(Tab const& tab);

    // The next pass over a page's fonts, for a page laid out before they
    // were all in: collected again from what has come, and the page laid
    // out in them.
    void continue_fonts(Tab& tab);

    // What the stylesheets are: the elements that carry them, so that a
    // script change elsewhere in the tree does not recompile every sheet.
    static std::string sheet_signature(dom::Node const& node);
    // (Into one string: the walk is of every node of the page, at every
    // refresh of it.)
    static void add_sheet_signature(dom::Node const& node, std::string& signature);

    // What an <img> names now, as the image passes choose it for this
    // viewport: the key its picture is kept under, empty when it names none.
    std::string image_source_key(Tab const& tab, dom::Element const& image, net::Url const& base);

    std::optional<net::Url> image_base(Tab const& tab);

    // The pictures a pass took: kept for layout, and for each <img> its
    // source noted and its document told — the element's load or error
    // event, in a task of the page's loop.
    void take_pictures(Tab& tab, layout::ImageMap& fresh);
    // Whether the page's load event waits for a picture of its own.
    bool pictures_awaited(Tab& tab);
    // The tab whose pictures are taken next: the one shown, or one behind it
    // whose page waits for them to be loaded.
    Tab* tab_owed_pictures();
    Tab const* tab_owed_pictures() const { return const_cast<Impl*>(this)->tab_owed_pictures(); }

    // An <img> in the tree whose source changed since its picture was had
    // (a script set a new src): its entry goes, and the next pass fetches
    // what it names now. Only elements in the tree are asked, so no entry
    // of an element that has gone is ever read through.
    void forget_changed_pictures(Tab& tab);

    // Where an <img>'s picture stands, for `complete`: had or broken once
    // its source's pass took it, on its way while it names a source not
    // taken yet. An element out of the tree is not fetched here, and counts
    // as naming none.
    bindings::ImageState image_state(Tab const& tab, dom::Element const& image);

    static bool has_unfetched_image(dom::Node const& node, layout::ImageMap const& images);

    // The page's hooks: what its scripts ask of the shell. Each keeps the
    // document, never the Tab, and looks the tab up when called.
    std::unique_ptr<bindings::Realm> make_realm(Tab& tab, net::Url const& url, bool media_document = false);

    // Styles, pictures and layout from the document as it stands: after
    // the parse, and again whenever its scripts changed something.
    void refresh_page(Tab& tab);

    // (An entry a session restored keeps the title it was saved with until
    // its page arrives; the line above that reads the title is guarded.)

    void render(Tab& tab);

    // The element a window point lands on: what is uppermost there.
    dom::Element const* element_under(Tab const& tab, int x, int y) const;

    // A window key as a page sees it.
    static bindings::KeyInit key_init_for(KeyEvent const& key);

    static std::optional<float> fragment_top(layout::Fragment const& fragment,
        dom::Element const* target);

    void scroll_to_fragment(Tab& tab, std::string const& fragment);

    // --- Loading -----------------------------------------------------------------

    void queue(std::size_t tab_index, net::Url url, Mode mode, bool https_first = false,
        std::optional<PostedForm> post = std::nullopt, bool typed = false, SentBy by = {}, HandedLoad handed = {});

    // The page a tab shows, as who sends it on.
    static SentBy sender_of(Tab const& tab);
    // The same, sending the reader to an address: with the referrer that the
    // page's policy gives there, or the link's that is under the pointer.
    static SentBy sender_of(Tab const& tab, net::Url const& to, dom::Element const* link = nullptr);
    dom::Element const* link_under_pointer(Tab const& tab) const;

    static void set_document(HistoryEntry& entry, std::string const& html);

    void fail_entry(HistoryEntry& entry, net::Url const& url, std::string const& error);

    // A response the engine cannot render, or one the server marked as an
    // attachment: saved with the mark of the web, never opened, and the
    // page says what landed where. Returns the status-bar text.
    std::string receive_download(HistoryEntry& entry, net::FetchResponse& response,
        std::string const* disposition, std::string const& referrer);

    // A file saved — or one that could not be — goes onto the list of
    // downloads, its place asked for where the reader wants to be asked; the
    // listing alone, which any thread may do; and what the status line says.
    std::uint64_t list_download(DownloadResult const& saved, std::string const& asked_name, std::string const& url, std::string const& type, std::size_t bytes);
    void note_download(DownloadResult const& saved, std::string const& asked_name, std::string const& url, std::string const& type,
        std::size_t bytes, std::uint64_t* listed_as = nullptr);
    static std::string download_words(DownloadResult const& saved, std::size_t bytes);
    // Both of a file the page has the whole of: saved, listed, and its place
    // asked for where the reader wants to be asked.
    DownloadResult save_listed(std::string const& name, std::vector<std::uint8_t> const& bytes, net::Url const& url, std::string const& referrer,
        std::string const& type);
    // A download begun of what is at an address: as it is listed, or nothing
    // where it could not begin.
    std::optional<std::string> start_download(net::Url const& url, std::string const& referrer, std::string const& container,
        std::string const& name = {});

    // What arrived is a browser theme — by its name (.xpi, .crx, .zip) or by
    // the type it came as — and converts as one: written among the reader's
    // themes, offered from now on, and put on. Its name; nothing for what is
    // anything else (an extension that is no theme, a zip of something else),
    // which is then the download it would have been.
    // For a page it is the window's side that does it (door::TakeTheme).
    static bool may_be_theme(std::string const& name, std::string const& type);
    static std::optional<Browser::ThemePreset> converted_theme(std::string const& name, std::string const& type,
        std::vector<std::uint8_t> const& bytes, std::string const& folder);
    void offer_theme(Browser::ThemePreset const& made);
    std::optional<std::string> adopt_theme(std::string const& name, std::string const& type,
        std::vector<std::uint8_t> const& bytes);

    // about:themes (ui/ThemeGallery.h): the reader's themes to put on, the
    // gallery of Firefox's — read from the add-ons site's catalogue now,
    // because the page was opened, and at no other time — and the box for a
    // Chrome theme's address. What the address asks for (?use, ?crx) is done
    // on the way.
    std::string themes_document(net::Url const& url, std::size_t tab_index, bool reload, bool own_page);

    // The themes page in a tab of its own, in front — or the tab that has it.
    void open_themes_page();

    void show_internal(std::string const& html, net::Url const& url, std::string const& status);

    void commit(Tab& tab, HistoryEntry entry, Mode mode);

    // Where the reader's settings ask for HTTPS everywhere, a page asked
    // for over plain HTTP is asked for over HTTPS in its place — a site of
    // the web, that is: not this computer, nor a machine of a private
    // network, nor a site the reader has chosen to go on to regardless.
    void upgrade_to_https(Pending& load) const;

    // Whether a failed HTTPS try may step down to plain HTTP by itself, as
    // it does for a bare host the reader typed: not where they have asked
    // for HTTPS everywhere, unless they said so of this site.
    bool may_fall_back_to_http(Pending const& load) const;

    // The warning in a failed load's place: the site as it would be asked
    // for over plain HTTP, and the way on to it, by a token only this page
    // knows — unless the site itself asked for HTTPS only (HSTS).
    void plain_http_warning(HistoryEntry& entry, net::Url const& tried, std::string const& error);

    bool perform(Pending const& queued);

    // What a fetched document's response makes of the entry being loaded:
    // where it ended up, its status and type, the policies its headers
    // state, and its bytes — or, for what is no page, the download it
    // becomes. False when the load ends here with nothing to show in the
    // tab: what arrived was a theme, and it is on.
    bool take_response(Tab& tab, Pending const& load, HistoryEntry& entry, net::FetchResult& result,
        std::string const& referrer, std::string& download_status);

    // History keeps a visit to the page a tab has come to: a page of the
    // web or a file, not one of the shell's own, an error's or a download's.
    void note_visit(Tab const& tab, bool typed = false);

    // And what the page is called, once that is known or has changed.
    void take_title(Tab& tab); // its document's, as it is now
    void note_title(Tab const& tab);

    // The end of every load: the entry goes into the tab's history and is
    // drawn, and the status line says how it went.
    void commit_loaded(Tab& tab, Pending const& load, HistoryEntry entry, std::string const& download_status,
        bool fell_back_to_http);

    // Whether a load begun on another thread has something to be taken up
    // with: its document has come, or what the parse will wait for has (or
    // has been waited on long enough).
    static bool navigation_ready(Navigating const& navigating);

    bool any_navigation_ready() const;

    // The sink a navigation's document is offered to: the download
    // manager's, which takes a response that is a file and tells `taken`
    // which download it has become — on the thread that fetches it.
    std::shared_ptr<net::BodySink> download_sink(std::string const& referrer, std::string const& container,
        std::shared_ptr<loading::TakenFile> const& taken);
    // The sink itself, on the window's side.
    static std::shared_ptr<net::BodySink> saving_sink(std::shared_ptr<DownloadManager> const& manager, std::shared_ptr<DownloadList> const& list,
        std::string const& referrer, std::string const& container, std::function<void(std::uint64_t download, std::string name)> taken);

    // What a link leads to, downloaded at the reader's asking whatever it
    // is — a page too — by the download manager; the tab stays where it is.
    void download_link(net::Url const& url);

    // What a link with a download attribute leads to, under the name it
    // asks for: a blob's bytes as the page made them, anything else fetched.
    void download_named(Tab& tab, net::Url const& url, std::string const& asked, std::optional<bindings::HostHooks::MadeHere> const& made);

    // A navigation that turned out to be a download: the file is the
    // manager's from here, and the tab stays on the page it shows.
    void download_began(Tab& tab, std::shared_ptr<loading::TakenFile> taken);

    bool any_navigating() const
    {
        return std::any_of(tabs.begin(), tabs.end(), [](Tab const& tab) { return tab.navigating.has_value(); });
    }

    // Takes up one load begun on another thread, where one is ready. Its
    // document's arrival is the first step: the HTTPS-first retry where that
    // is due, a download or a theme where that is what came, and for a page
    // the stylesheets and scripts its markup names asked for together —
    // which are then waited for HERE, a turn of the loop at a time, and not
    // by a parser holding the window still. Their arrival is the second:
    // the page is committed, parsed and drawn with what it needs to hand.
    bool advance_navigations();

    // --- Navigation --------------------------------------------------------------

    // What was typed, as an address: a URL, or a bare host, which is tried
    // over HTTPS first. Nothing for what is neither.
    static std::optional<net::Url> address_of(std::string const& typed, bool& https_first);

    // Address-bar semantics: an address is gone to; anything else — and
    // anything written after a question mark — is words to search for.
    void navigate(std::string const& typed_raw);

    // Words that are no address go to the search engine the reader chose.
    // None is chosen for them: until one is, the words open the page where
    // one is chosen, and nothing typed has gone anywhere.
    void search_for(std::string const& words);

    void set_search_engine(std::string const& name, std::string const& url);

    // --- Settings ------------------------------------------------------------
    //
    // The store is one, the shell's and every page's (ui/Settings.h); what a
    // setting does is the shell's to do — the zoom every site begins at, the
    // theme, where downloads go — so whoever changes one says so, and the
    // shell acts on what the store holds now. It looks for itself at every
    // step as well: the file is read again when it is edited.

    void settings_changed();

    // How every page looks by the reader's settings, and by their desktop
    // where a setting leaves it to that: dark or light, moving or still,
    // and the text of a page that names no font or size of its own. The
    // preferences are the whole program's (css::page_preferences); a page
    // sees that they moved the next time it is brought up to date, so each
    // is asked to be — the one in front at once.
    void use_page_looks(Settings const& now);

    // What the address bar says of the connection of the page in front:
    // nothing for a page that is not of the web, or while the field is
    // being written in. Secure is a page that came over HTTPS with a
    // certificate that checked out; a page over plain HTTP, and one reached
    // through a certificate exception the reader made, say so in words. A
    // page of this computer or the reader's own network, and a page the
    // shell wrote in a site's place (an error, a warning), wear the dot of
    // what is not secure without the words.
    struct SiteMark {
        bool secure = false;
        bool words = false;
    };
    std::optional<SiteMark> site_mark() const;

    // The theme's file the settings name: the one a build ships for none.
    std::string theme_file_wanted(Settings const& now) const { return now.theme.empty() ? shipped_theme_file : now.theme; }

    void take_settings();

    static std::string new_tab_look_of(Settings const& set);

    // A new-tab page that is open shows the page as it is set now: one made
    // before a change is made again. (The page that made the change itself
    // has drawn it: `new_tab_drawn`.) Each keeps the wallpaper it took where
    // that is still one of those to take from.
    void refresh_new_tab_pages();

    // The extension whose proxy settings are in force, with what they come
    // to: of the extensions that are on and made settings that can be read,
    // the one installed last. (A page's own shell asks the store just the
    // same: it draws the settings page, which names it.)
    struct ProxyControl {
        ext::Installed entry;
        ext::ExtensionProxy proxy;
    };
    std::optional<ProxyControl> proxy_control() const;

    // The proxy requests go through: what the browser was started with,
    // else what an extension that controls it says, else the reader's
    // settings. The network's settings are the whole program's
    // (net/Proxy.h).
    void use_proxy();

    // The languages pages are asked for: the reader's list, else the
    // system's own language with English after it.
    void use_languages();

    // Where downloads go: the folder the reader named, else the desktop's.
    void use_downloads_directory();

    // about:search (ui/Search.h): the engines to choose from. What its
    // address asks — an engine chosen, one written in, none — is done only
    // when the page itself asked; with words waiting, the search follows.
    std::string search_document(net::Url const& url, HistoryEntry& entry, std::size_t tab_index, bool own_page);

    // #rrggbb for a color.
    static std::string hex_of(Color const& color);

    // Where a theme on offer comes from, by its file: the build's own, the
    // reader's, or one converted from another browser's.
    enum class ThemeFrom { Shipped, Own, Converted };
    ThemeFrom theme_from(std::string const& path) const;

    // One of the reader's own themes taken away, by its name: its file, or
    // for one converted from another browser's the folder of its conversion.
    // The shipped theme is put on first when the one going is on. What
    // happened, in words.
    std::string remove_theme(std::string const& name);

    // The containers as they are now, for the shell to keep and every page
    // to know: said by the settings page that changed them.
    void containers_set(std::vector<Browser::Container> now, std::string removed = {});

    // A folder handed to the desktop to show; what the page says of it.
    std::string show_folder(std::string const& path, std::string const& called);

    // about:settings (ui/SettingsPage.h), drawn as things stand once what
    // its address asks has been done — which is done only when the page
    // itself asked. An address that did something is not one to come back
    // to: the entry keeps the view's.
    std::string settings_document(net::Url const& url, HistoryEntry& entry, std::size_t tab_index, bool own_page);

    // A settings page that is open shows the settings as they are: one drawn
    // before a change made elsewhere — the menu's switch, the file edited —
    // is drawn again. (The page that made a change itself has drawn it.)
    void refresh_settings_pages();

    // --- Site information (ui/SitePage.h) -------------------------------------
    //
    // What is known of a site and what the reader has said of it, on
    // about:site: its connection as the TLS client settled it, the
    // certificates it showed, what it may do, its cookies and what it
    // stored. The dot at the address bar's left end opens a menu with the
    // gist and the way there.

    static std::string hex_with_colons(std::span<std::uint8_t const> bytes);

    // A name as the reader is told it: the common name, else the whole of it.
    static std::string name_shown(tls::Name const& name)
    {
        return !name.common_name.empty() ? name.common_name : !name.display.empty() ? name.display : std::string("(no name)");
    }

    static SitePageContent::Certificate certificate_shown(tls::Certificate const& certificate, std::int64_t now, bool servers_own);

    // What a site's answer to a permission is, as the page and the menu
    // write it: "allow", "block" or "ask".
    std::string permission_answer(std::string const& permission, std::string const& origin) const;

    // The reader's answer for a site, taken: false for a permission that is
    // none or an answer that is none.
    bool set_permission(std::string const& permission, std::string const& origin, std::string const& to);

    // The containers whose cookies a site's page lists and deletes: the
    // reader's own, or in a private tab the private tabs' one — each side
    // sees nothing of the other's.
    std::vector<std::string> site_cookie_containers(bool private_view);

    // Everything the page says of one site, by its origin: as a private tab
    // sees it with `private_view`.
    SitePageContent::Site site_facts(std::string const& origin, bool private_view);

    // Every site that has something kept, for the page's list: by what set
    // cookies, what stored something, and what the reader gave an answer.
    std::vector<SitePageContent::Listed> sites_listed();

    std::string site_document(net::Url const& url, HistoryEntry& entry, bool own_page, bool private_view);

    // The origin of the page in front, where it is a page of the web.
    std::optional<std::string> site_in_front() const;

    void open_site_page(std::string const& origin);

    // The menu under the address bar's dot: how the page came, in a line;
    // the certificate; what the site keeps here; what it may do, each to be
    // changed in place; and the way to its page.
    void open_site_menu();

    // The settings page in a tab of its own, in front — or the tab that has
    // it — at one of its sections.
    void open_settings(std::string const& section = {})
    {
        open_own_page(section.empty() || section == "general" ? std::string("about:settings") : "about:settings?section=" + section);
    }

    // --- What the address bar offers ---------------------------------------------
    //
    // As the reader types, a list opens under the address bar: what Enter
    // would do, first, and under it the open tabs, the bookmarks and the
    // visited pages that answer what was typed, the likeliest first. The
    // arrow keys move along it — the field showing each row's address —
    // Enter or a press takes one, Escape closes it and puts back what was
    // typed. Typed at the field's end, the beginning of an address the
    // reader goes to is written out for them, selected, so that the next
    // letter takes its place and Enter goes there.

    // What the field would hold with the likeliest address written out: to
    // the end of its host while the reader is still typing the host, and
    // the whole address past that. Empty when the address does not begin
    // with what was typed, or is no page of the web.
    static std::string completion_of(std::string const& typed, std::string const& url);

    // An address as it is typed and offered: without its scheme, and
    // without a leading "www.".
    static std::string_view address_shown(std::string_view url);

    void close_suggestions();

    // The list is made again for what the field holds. `may_complete`: the
    // reader has just typed (and not taken away), so the likeliest address
    // may be written out after it.
    void suggest(bool may_complete);

    // Up and Down along the list: the field shows the row's address — a
    // search's words — and the first row puts back what was typed.
    void move_suggestion(int delta);

    // `disposition`: where an extension is told to show what its row leads to.
    void accept_suggestion(std::size_t index, std::string_view disposition = "currentTab");

    // The bar while it is an extension's. The first: whether it is, the
    // rows made and the extension told of what is written.
    bool suggest_from_extension();
    void tell_keyword(std::string const& extension, std::string_view event, std::string const& args_json);
    void leave_keyword();
    void enter_keyword(Suggestion const& row, std::string_view disposition);
    void delete_keyword_row(std::size_t index);
    ext::ApiAnswer keyword_call(ext::Installed const& installed, ext::Loaded const& loaded, std::string_view method, JsonValue const& args);

    // The rows as they are shown (for scripts): each "title — detail", the
    // chosen one in [brackets], joined by " | "; empty while the list is shut.
    std::string suggestions_text() const;

    void open(net::Url const& url, SentBy by = {});

    void go(int delta);
    void go_in(Tab& gone, int delta);
    // The tab's history as its pages know it, in step with its entries.
    std::shared_ptr<bindings::SessionHistory> const& session_of(Tab& tab);

    void reload();

    // A new tab opens on the new-tab page, the address bar empty and
    // focused: the blank entry becomes the page, in place. In a container
    // when one is named; the status line says which.
    void new_tab_in(std::string const& container);

    // The blank tab in front becomes the new-tab page, in place.
    void become_new_tab_page(std::string const& container);

    void new_tab() { new_tab_in({}); }

    // Alt+Home: the home page in the tab in front — the new-tab page when
    // the reader has named none.
    // Where there are several, the first; the others open in tabs behind
    // it, in their order, as Firefox opens a home of several pages.
    void go_home();

    // The first of the home pages, where the reader has named any.
    std::optional<net::Url> first_home_page() const;

    // Whether a file is a picture the new-tab page can show, by its name's
    // ending: the still ones and the ones that move.
    static bool is_wallpaper_file(std::filesystem::path const& path);

    // Whether it is a video the page can play behind its words.
    static bool is_wallpaper_video(std::filesystem::path const& path);

    // A folder's pictures — and its videos, where `videos` asks for them — in
    // name order; not those of the folders in it.
    static std::vector<std::filesystem::path> wallpaper_files(std::string const& folder, bool videos = false);

    static std::string file_address(std::filesystem::path const& path);

    // Whether a tab is the one the reader is looking at, as its own page's
    // shell knows it too.
    bool is_in_front(Tab const& tab) const { return engine_self ? page_shown : &tab == active_tab(); }

    // The pictures the theme's folder holds, as file: URLs in name order,
    // begun at the one whose turn it is: each new tab opens on the next
    // picture, and the page cycles from there.
    std::vector<std::string> new_tab_pictures(Tab const* tab);

    // What lies behind the new-tab page, as the reader set it: the theme's
    // pictures (new_tab_pictures), or one wallpaper — Sashfold's own or
    // the reader's — and why there is none where one was asked for.
    // A wallpaper taken at random is the tab's from then on (`tab`): the
    // page is made again every time it is shown, and shows the same one.
    struct NewTabBackdrop {
        std::vector<std::string> pictures;
        bool wallpaper = false; // not the theme's own: the words over it are light
        std::string note;
    };
    NewTabBackdrop new_tab_backdrop(Settings const& set, Tab* tab);

    // The new-tab page as of this moment: the local time, the date in
    // words, the theme's colors and its pictures, and how the reader set
    // it with its cog. Its address may ask for the cog's panel to be open
    // (customize=1) and for one of the page's own settings to be changed
    // (set=<key>&to=<value>): a change is made only when it was asked from
    // the page itself (`own_page`) and only to a setting that is the
    // new-tab page's, and the entry then keeps the address of what is
    // shown, which is not one that asks for anything.
    std::string new_tab_document(Tab* tab, net::Url const* url = nullptr, HistoryEntry* entry = nullptr, bool own_page = false,
        std::size_t tab_index = 0);

    // The host of a site as the history counts sites by, in small letters
    // and without its www.
    static std::string site_host(std::string const& where);
    static std::string icon_address(std::string const& png);
    // The icon of a bookmark for an address, where there is one: the only
    // place a site's icon is kept.
    std::string bookmark_icon(std::string const& where) const;

    // The focus timer runs in the shell, whatever page is in front: when it
    // is over, the reader is told by a notice of the desktop's.
    bool advance_focus_timer();
    std::optional<double> next_focus_timer_ms();

    // What the page is told when it asks for a change by itself, without
    // being loaded again: its parts as they then are.
    std::string new_tab_answer(Tab& tab, std::string_view query)
    {
        return new_tab_parts(asked_new_tab(&tab, query, tab.current(), true, index_of(tab)));
    }

    NewTabPage asked_new_tab(Tab* tab, std::string_view query, HistoryEntry* entry, bool own_page, std::size_t tab_index);

    // A tab with somewhere to come back to: one that never left the blank
    // page or the new-tab page is not kept, as no browser keeps it.
    static bool worth_reopening(Tab const& tab);

    // The tab about to close goes on the stack of those that can come back,
    // and the oldest falls off the far end.
    void remember_closed(std::size_t index);

    // The tab closed last comes back where it stood, in front, with its
    // history and the place it had scrolled to; its page is drawn from the
    // bytes kept, or fetched when a session brought it over without them.
    void reopen_closed_tab();

    // A tab beside the one it copies, in front, with the same history at the
    // same place, in the same container; nothing is fetched for it.
    void duplicate_tab(std::size_t index);

    // --- Pinned tabs ----------------------------------------------------------------

    // How many tabs are pinned: they are the strip's first, in a row.
    std::size_t pinned_count() const;

    // A tab taken from one place in the strip to another, the tabs between
    // moving over by one. Whatever names a tab by where it stands — a load
    // under way, a window asked for, the tab in front — follows its tab.
    void move_tab(std::size_t from, std::size_t to);

    // Pinning takes a tab to the end of the pinned tabs, unpinning to the
    // first place after them: where both browsers put it.
    void set_pinned(std::size_t index, bool pinned);

    // A tab whose history came with it is shown from what it holds.
    void show_kept(std::size_t index);

    // The reader asks for a tab to close: a page that would have them asked
    // about what they would lose is asked first, in front of them, and the
    // tab closes when it answers. Asked again before that — the page's
    // script may be too busy to answer — the tab just closes.
    void request_close(std::size_t index);
    bool page_agrees_to_close(std::size_t index, bool with_window);
    // The same for the whole window: each page that wants the reader asked,
    // in turn, and the window closes once all of them may go.
    void request_close_window();

    std::uint64_t tab_after_closing(std::size_t index) const; // 0: its neighbor
    void close_tab(std::size_t index);

    void select_tab(std::size_t index);

    // Ctrl+Tab by recent use: the first press goes to the tab the reader had
    // in front before this one, the next to the one before that, and so on
    // round, in an order taken when the first was pressed — so that going
    // through the tabs does not shuffle them. Anything else the reader does
    // ends the round (end_tab_cycle), and the tab then in front is the one
    // looked at last.
    void cycle_tabs_by_use(bool backwards);

    void end_tab_cycle();

    // --- Bookmarks ----------------------------------------------------------------

    // Whether the bar is shown: when it holds something, and the reader's
    // setting for it says so — always, never, or on the new-tab page alone.
    bool bookmarks_bar_shown() const;

    // What a bookmark is called on the bar and in a menu.
    static std::string bookmark_label(BookmarkNode const& node)
    {
        return !node.title.empty() ? node.title : node.folder ? std::string("(no name)") : node.url;
    }

    // What the bar shows of a bookmark, by the reader's setting for it: its
    // icon, its name, or both. A folder keeps its name whatever is set: its
    // icon says nothing of what is in it.
    bool bar_shows_icon() const { return bookmarks.bar_look() != BookmarksBarLook::NamesOnly; }
    bool bar_shows_name(BookmarkNode const& node) const { return bookmarks.bar_look() != BookmarksBarLook::IconsOnly || node.folder; }

    // How wide each of the bar's bookmarks is — its icon, its title up to
    // the widest a bookmark may be, the room about them — measured when the
    // bookmarks, the scale or the theme change, not at every layout. The
    // widest is the theme's for names of medium length, half of it for
    // short ones and twice it for long ones; a separator is a line with a
    // little room about it.
    std::vector<int> const& bookmark_widths() const;

    // A bookmark's icon, decoded once for as long as the bookmarks stand.
    std::shared_ptr<Bitmap const> bookmark_icon(BookmarkNode const& node) const;

    // The page in front, when it is one a bookmark can stand for: not the
    // page the shell draws for an address that failed.
    HistoryEntry const* bookmarkable_entry() const;
    bool can_bookmark_page() const { return bookmarkable_entry() != nullptr; }
    bool page_bookmarked() const;

    // Ctrl+D and the star: onto the bar, as both of those browsers put a new
    // bookmark, under the page's title and with its icon; a page already
    // bookmarked has the bookmark taken away.
    void bookmark_page();

    // Ctrl+Shift+B: shown, or not at all. (On the new-tab page alone is the
    // page's own choice, under Manage bookmarks.)
    void toggle_bookmarks_bar();

    void open_bookmark(std::uint64_t id, bool in_a_tab_of_its_own);

    // A folder's bookmarks as a menu's rows, its folders as submenus. What a
    // row does is settled by the bookmark's id, not by a pointer into the
    // tree, which may have changed by the choosing.
    std::vector<MenuItem> bookmark_menu_items(std::vector<BookmarkNode> const& nodes, std::size_t from);

    // A press on the bar: a bookmark opens — in a tab of its own for the
    // middle button or with Ctrl — a folder drops its menu under itself, and
    // the chevrons drop the bookmarks that did not fit.
    void press_bookmark_under(Hover what, std::size_t index, int button);

    // The menu of the bookmarks that did not fit, under the chevrons; and of
    // a folder shown on the bar, under the folder.
    void open_bar_overflow(ChromeLayout const& c);
    void open_bar_folder(ChromeLayout const& c, std::size_t index);

    // --- Bookmarks carried by the pointer -----------------------------------------

    static constexpr std::uint64_t carry_overflow = ~std::uint64_t { 0 }; // "rests on the chevrons"
    static constexpr double carry_opens_after_ms = 400; // held over a folder of the bar this long, its menu opens

    bool carrying() const { return carry && carry->under_way; }

    // A press that may become a carrying: remembered until the button comes
    // up or the pointer has moved far enough.
    void press_to_carry(BookmarkCarry held, int x, int y);

    // The page a tab shows, as a bookmark of it would be made (what the
    // star would bookmark): nothing for a tab with no page, or with an
    // error page.
    static std::optional<std::pair<std::string, std::string>> page_to_bookmark(Impl const& shell, Tab const& tab);

    // The mark at the head of the address bar, which stands for the page:
    // the room it is taken by.
    Rect address_mark(ChromeLayout const& c) const;

    // Whether a folder is the node or lies under it.
    bool folder_is_within(std::uint64_t folder, std::uint64_t node) const;

    // The address a drag carries and what to call it: the first of its
    // text/uri-list, named by the words of the link it was (text/html) or by
    // the second line of text/x-moz-url.
    static std::optional<std::pair<std::string, std::string>> link_dragged(std::vector<std::pair<std::string, std::string>> const& data);

    // What a drag from the page that manages the bookmarks carries beside
    // the link: which of the reader's bookmarks it is.
    static constexpr char const* own_bookmark_format = "application/x-sashfold-bookmark";
    static bool on_bookmarks_page(Tab const& tab);

    // A page's drag that carries a link, while the pointer is over the
    // bookmarks bar or a bookmarks menu open for it: the bookmarks' to take,
    // as a bookmark made where the link is let go (one of the reader's own,
    // carried from the page that manages them, is moved there instead). True
    // while it is theirs; off the bar again the drag is the page's as before.
    bool page_link_over_bookmarks(int x, int y, std::vector<std::pair<std::string, std::string>> const& data);

    // The pointer moved with the button that pressed still held. True when
    // the move was the carrying's, and nothing else is to follow it.
    bool carry_moved(int x, int y);

    // Where what is carried would be put from where the pointer is.
    void aim_carry();

    // Held over a folder of the bar, or over the chevrons, long enough: its
    // menu opens, for what is carried to be put at a place inside.
    std::optional<double> next_carry_ms() const;
    bool advance_carry();

    // The bookmarks were changed from the bar: a page that manages them,
    // open in any tab, is drawn again from what they are now.
    void refresh_bookmarks_pages();

    // Given up: nothing is moved, and a menu opened for it shuts.
    void end_carry();

    // The button came up. Unmoved, the press was a click: a bookmark opens,
    // a menu's row is chosen, the address takes the keyboard. Carried, it is
    // put where the mark showed.
    void drop_carry();

    // For scripts: what is carried and where it would go, in a few words.
    std::string carry_text() const;

    // What is carried, drawn at the pointer, and the mark of where it would
    // go: a line between two bookmarks, a ring round what it would go into.
    void paint_carry();

    // The menu of one bookmark on the bar.
    void open_bookmark_menu(std::size_t index, int x, int y);

    // The menu of the bar itself, and of the star.
    void open_bookmarks_bar_menu(int x, int y);

    // about:bookmarks, in the tab that already shows it when one does; with
    // an id, the form for that bookmark.
    void open_bookmarks_page(std::optional<std::uint64_t> editing = std::nullopt);

    // One of the shell's own pages, by its address: in the tab that already
    // shows that page when one does, else in a tab of its own, in front.
    void open_own_page(std::string const& its_address);

    // --- Downloads -------------------------------------------------------------------

    // A file handed to the desktop, to be opened or shown in its folder.
    // What the status line or the page says of it.
    std::string open_download(DownloadEntry const& entry, platform::OpenAs how);

    // A request the desktop did not take is said in the status line of the
    // tab in front: the reader asked for something and nothing came of it.
    // True when there was one.
    bool hear_desktop();

    bool desktop_answers_waiting() const;

    // When a download arrived, as its row says it: today and yesterday by
    // name, any other day by its date, then the time of day.
    std::string download_when(std::int64_t at, std::int64_t now) const;

    // The page of the reader's extensions (ui/AddonsPage.h), drawn as the
    // list stands once what its address asks has been done — one installed,
    // turned off or on, removed — which is done only when the page itself
    // asked. An address that acted is not one to come back to: the entry
    // keeps the plain page's.
    std::string addons_document(net::Url const& url, HistoryEntry& entry, std::size_t tab_index, bool own_page);

    // An extension fetched from one of the two stores by the address of its
    // page there, and offered. Mozilla's catalog is asked where the package
    // is and what hash it must have; Chrome's is fetched by its id, and its
    // signature has to name that id. Nothing is installed here.
    std::optional<ext::Offer> offer_from_store(std::string const& pasted, std::size_t tab_index, AddonsPageContent& content);

    // The page about the reader's downloads (ui/DownloadsPage.h), drawn as
    // the list stands once what its address asks has been done — a file
    // opened, shown, downloaded again, taken off the list — which is done
    // only when the page itself asked.
    std::string downloads_document(net::Url const& url, HistoryEntry& entry, std::size_t tab_index, bool own_page);

    // A downloads page that is open is drawn again when the list has changed
    // under it — a file that arrived in another tab, a picture saved — with
    // the search the reader had. Not the page that changed the list itself,
    // which shows it already, nor one with a load on its way, which will.
    // And the list in front is drawn again about once a second while a
    // file is on its way, for how much of it has arrived.
    bool downloads_progress_due() const;
    static bool shows_downloads(Tab const& tab);

    void refresh_downloads_pages();

    // Whether the list has changed since its open pages were looked over:
    // a step for the window to take.
    bool downloads_pages_stale() const;

    // How much of what is on its way has arrived, in sixteenths: what the
    // toolbar's button draws, and is drawn again for. -1 when a file on
    // its way has not said how large it is.
    int downloads_fraction_drawn() const;

    // The list of downloads come to the front is its news seen.
    void downloads_looked_at();

    void see_downloads_in_front();

    // --- The status bar while files are on their way

    static constexpr double foot_stays_ms = 5000; // after the last of them has come, or stopped coming
    static constexpr double foot_step_ms = 250; // between two tellings of how far they are
    static constexpr double foot_stalled_ms = 4000; // with nothing arriving
    bool advance_download_bar();
    std::string downloading_words(std::string const& name) const;
    std::optional<double> next_download_bar_ms() const;
    std::string download_bars_folder() const;
    void use_download_bar(); // the setting's or the theme's, read anew
    bool take_download_bar(); // what use_download_bar began, once it is there
    void preview_download_bar(DownloadBarPreview const& preview);
    bool advance_download_bar_preview(double now);
    void end_download_bar_preview();
    std::string download_bars_document(net::Url const& url, HistoryEntry& entry, bool own_page);
    void tell_download_bar(); // its words and its state, from the list
    Rect paint_download_bar(ChromeLayout const& c, bool tube_alone = false); // what it painted
    bool paint_downloads_panel_alone(); // false: the window has to be painted
    bool something_floats(bool but_downloads_panel);
    // Whether anything of the shell's may lie over its header or its status
    // bar: neither is then drawn again alone, which would draw over it.
    bool something_floats();
    // Whether bars stand still but for how full they are: the reader asked
    // for less motion, or for no animation.
    bool download_bars_still() const { return motion_reduced || download_animation == "none"; }

    // --- The downloads button's panel

    static constexpr double downloads_panel_stays_ms = 6000; // one that opened by itself, after the last news
    static constexpr double downloads_panel_after_ms = 1500; // and after the pointer has left it
    static constexpr double downloads_panel_step_ms = 100; // between two drawings of what has arrived

    // Opened by the reader, which is having seen the news, or by itself for
    // a download that began.
    void open_downloads_panel(bool by_reader);

    void close_downloads_panel();

    // Its rows as the list stands. True when they changed.
    bool refresh_downloads_panel();

    // The panel, placed under its button; none (and closed) once the button
    // has gone with the last of the list.
    bool downloads_panel_placed();
    bool over_downloads_panel(int x, int y) { return downloads_panel_placed() && downloads_panel->bounds().contains(x, y); }

    // After a press or a key in it: what was asked is done.
    void downloads_panel_acted();

    // Files the reader asked to have opened when they are whole.
    void open_what_is_done();

    bool advance_downloads_panel();

    std::optional<double> next_downloads_panel_ms();

    // The list latest first, by name, joined by " | "; one that failed in
    // (parentheses). For scripts.
    std::string downloads_text() const;

    // A day as the history page heads its visits with it: today and
    // yesterday by name, every day by its date.
    std::string history_day(WallTime const& of, WallTime const& today, WallTime const& yesterday) const;

    // The page about the reader's history (ui/HistoryPage.h), drawn as it
    // stands once what its address asks has been done — a visit taken away,
    // browsing data cleared — which is done only when the page itself asked.
    std::string history_document(net::Url const& url, HistoryEntry& entry, bool own_page);

    // Clear browsing data, as the history page's form asked: what was
    // marked, from as far back as the range reaches. What it did, in words.
    // What the reader has the browser let go of as it closes — history,
    // cookies with what sites stored, the cache — is let go of whole. Done
    // as the window closes and, for a run that was ended without closing,
    // again at the next start, where it finds nothing after a clean close.
    void clear_for_close();

    std::string clear_browsing_data(HistoryRequest const& request);

    // YYYY-MM-DD, by the shell's own clock: what a bookmarks file written out
    // and a copy kept before a restore are named by.
    std::string today() const;

    // The page about them (ui/BookmarksPage.h), drawn as the tree stands once
    // what its address asks has been done: to the tree itself, to the tabs —
    // a folder opened all at once — and to this machine's files — bookmarks
    // brought in from another browser or a bookmarks file, written out,
    // a dated copy put back. Only what was asked from the page itself is done
    // (Pending::own_page); from anywhere else the address is only looked at.
    // An address that did something is not one to come back to: the entry
    // keeps the address of the view.
    std::string bookmarks_document(net::Url const& url, HistoryEntry& entry, std::size_t tab_index, bool own_page);

    // What a tab's document resolves its relative URLs against (HTML §2.4.3):
    // the entry's own URL, or the href of the document's base element.
    static net::Url base_of(Tab const& tab, HistoryEntry const& entry)
    {
        return tab.document ? html::document_base_url(*tab.document, entry.final_url) : entry.final_url;
    }

    // --- Hit testing --------------------------------------------------------------

    // What a box that clips holds cannot be reached outside its padding
    // box, on the axes it clips: `overflow: clip visible` holds the sides
    // in and lets the content run off the top and bottom. Since a box that
    // scrolls moves its content within that box, a link that has been
    // scrolled out of sight is out of reach as well — which is the whole
    // point of the clip.
    static bool reachable_within(layout::Fragment const& box, float px, float py)
    {
        return paint::within_clip(box, px, py);
    }

    // What the reader is pointing at in a laid-out document: the element
    // whose words, picture, control or box is uppermost at a page point, in
    // the painter's own order — so a link laid over a whole card answers
    // for the card, and what a box with `pointer-events: none` covers
    // answers through it. One lookup serves the page's events, its links,
    // its controls and the inspector: they cannot disagree about what is
    // under the pointer.
    static dom::Element const* target_at(layout::Fragment const& root, float px, float py, css::StyleMap const& styles);
    // Whether what the point is on belongs to an extension — drawn in the
    // page by its script, or a frame of its own pages — and the page around
    // it keeps the reader from seeing it: made see-through, or covered by
    // something a press falls through. Such a press is no one's choice.
    bool on_unseen_extension_part(Tab const& tab, float px, float py, std::vector<FrameStep> const& chain);

    // The page coordinates of a window point inside the content area.
    std::optional<std::pair<float, float>> page_point(int x, int y) const;

    // What the page has under a window point, for the events the pointer
    // sends it: the element, the realm it belongs to (a frame's own, for a
    // point inside one), and the point in that document's client
    // coordinates. Nothing when the point is off the page or on no element.
    struct PageHit {
        Tab* tab = nullptr;
        FrameView* view = nullptr;
        bindings::Realm* realm = nullptr;
        dom::Element* element = nullptr;
        bindings::MouseInit init;
    };
    std::optional<PageHit> page_hit(int x, int y);

    // The page hears where the pointer is (Realm::pointer_moved): the
    // element under it, or none when it is off the page; a realm the
    // pointer left (another frame's) hears that first. Only the engine of
    // a page does this; a shell that keeps the chrome alone forwards the
    // point to the engine (update_hover).
    void tell_page_pointer(int x, int y);

    // The cross of a search box shows while the pointer is over the box.
    void point_at_search(Tab& tab, dom::Element const* element);

    // Whether a realm the pointer or a press was told of is still a
    // document's of this tab: the page's own, or one of its frames'.
    static bool realm_in_frames(DrawnFrames const& frames, bindings::Realm const* realm);
    static bool realm_alive(Tab const& tab, bindings::Realm const* realm)
    {
        return realm != nullptr && (tab.realm.get() == realm || realm_in_frames(tab.frames, realm));
    }

    // The control under a window point: its own box, or the control a
    // <label> whose text was hit stands for.
    dom::Element const* control_at(int x, int y);

    // What the page asks the pointer to look like at a window point (CSS UI
    // 4 `cursor`): the computed keyword of what is uppermost there, a
    // frame's document answering for a point inside it, and whether that
    // is a line's words, which `auto` shows an I-beam over.
    struct CursorAsk {
        css::Cursor keyword = css::Cursor::Auto;
        bool over_words = false;
    };
    CursorAsk cursor_ask_at(int x, int y);

    // Whether what is uppermost at a point of a document is content the page
    // made unselectable (user-select: none, css-ui-4 §6.1): a press there
    // begins no selection.
    static bool unselectable_at(layout::Fragment const& root, css::StyleMap const& styles, float x, float y);

    // The window's shape for a keyword other than auto.
    static platform::Cursor shape_of(css::Cursor keyword);

    // A link under a window point: its URL, resolved against the document it
    // is in; the frame that document is shown in, when it is a frame's; and
    // its target attribute.
    struct LinkHit {
        net::Url url;
        dom::Element const* frame = nullptr;
        std::string target;
    };

    std::optional<LinkHit> link_under(int x, int y);

    std::optional<net::Url> link_at(int x, int y);

    struct TextHit {
        int x = 0;
        int y = 0;
    };

    // `skip` counts down the runs that hold the text and are passed over: the
    // nth of them is asked for with n - 1.
    std::optional<TextHit> find_text_in(layout::Fragment const& fragment, std::string const& needle,
        Tab const& tab, ChromeLayout const& c, std::size_t& skip) const;

    void refresh_hover();

    void update_hover(int x, int y);

    // A button that went down on the page is the page's: pressed at the
    // point of its own frame, and its coming up told to it (mouse_up).
    void press_page(int x, int y, int button, platform::Modifiers const& modifiers);

    // The clipboard rides the window's connection, and is the window's
    // thread's alone to touch. A page with a thread of its own is told what
    // is on it when what the reader does may ask for it — the press that
    // opens the page's menu, a paste — and hands what it copies to the
    // shell to put there.
    // (Its text and its markup both: a copy from a page carries text/html.)
    // (Set with the paste that hands it over, and taken by it: `fresh`.)
    std::optional<platform::ClipboardContent> clipboard_told;
    bool clipboard_fresh = false;
    // Whether there was anything to paste, told with a press that opens a
    // menu (which offers Paste by it, and reads only if it is chosen).
    bool clipboard_offered = false;
    bool clipboard_has_something() const;

    // The clipboard, read without the window's thread waiting for the
    // program that holds it (platform::start_clipboard_read): what is to be
    // done with it waits in `deferred`, and so does everything asked of the
    // page in front after it, so that nothing overtakes the paste.
    struct WakeSink {
        std::mutex mutex;
        std::function<void()> wake;
    };
    std::shared_ptr<WakeSink> wake_sink = std::make_shared<WakeSink>();
    struct Deferred {
        std::shared_ptr<platform::ClipboardRead> read;
        std::function<void(std::optional<platform::ClipboardContent>)> then;
    };
    std::deque<Deferred> deferred;
    void with_clipboard(std::function<void(std::optional<platform::ClipboardContent>)> then);
    // What waited on a read that has come, in order. True when any ran.
    bool hear_clipboard();
    void key_into_page(std::size_t tab, KeyEvent const& key);
    // A paste the page's engine asks for (its menu's Paste, its own Ctrl+V
    // when nothing was told): read here, handed to that page.
    void paste_into_page(std::size_t tab);
    std::optional<platform::ClipboardContent> read_clipboard_content() const;
    std::optional<std::string> read_clipboard() const;
    std::uint64_t clipboard_writes = 0;
    void write_clipboard_content(platform::ClipboardContent const& content);
    void write_clipboard(std::string const& text)
    {
        write_clipboard_content(platform::ClipboardContent { text, {}, {} });
    }

    // The page hears `copy`, `cut` or `paste` first (Clipboard API §5): a
    // listener that cancels it takes the action as its own, and what it
    // put in clipboardData is what the clipboard holds. True when the page
    // took it.
    bool page_took_clipboard(Tab& tab, std::string_view type, platform::ClipboardContent const* pasted = nullptr);

    // What the page's selection copies as: its text, and its markup.
    platform::ClipboardContent page_selection_content(Tab& tab);

    // A key the page is to hear, and then its engine's own handling of it.
    void key_to_page(KeyEvent const& key);

    // --- The command palette ----------------------------------------------------

    static std::string ascii_lowercase(std::string_view text);

    // Every command the shell has right now, in the order the palette
    // lists them: the tabs, the containers and the themes by name.
    std::vector<Command> palette_command_list();

    // The commands whose labels carry every word of the query, in order.
    void filter_palette();

    void open_palette(std::string const& query);

    void close_palette();

    // The first of the matches shown: the list scrolls to keep the
    // highlighted one among the rows.
    std::size_t palette_first_shown() const
    {
        return palette_index >= palette_rows_shown ? palette_index - palette_rows_shown + 1 : 0;
    }

    std::string palette_selection() const;

    // Runs the match at `which` among the matches: the palette closes
    // first, since the command may open something of its own.
    void run_palette_match(std::size_t which);

    void edit_palette(KeyEvent const& key);

    void type_into_palette(char32_t code_point);

    // A theme preset chosen: put on now, and left for the host to keep.
    void put_on_theme(std::string const& path);

    // The same, asked by the page of one of the shell's tabs, which has put
    // the theme on already.
    void put_on_theme_from(std::string const& path, std::size_t from);

    void set_base_theme(Theme loaded);

    // The pictures the theme names, read and decoded, a surface at a time.
    // One that cannot be had — no such file, too large, in no format
    // decoded here — is left out, the rest of the theme stands, and
    // theme_problems says which and why.
    void load_theme_pictures();

    // A theme's pictures that move take the frames that have come due. Only
    // the header is to be painted again for it — the page under it has not
    // changed, and painting a page ten times a second for a tab strip's
    // sake is what makes a moving theme cost something. A window that slept
    // (a stall, a suspended machine) does not play back what it missed.
    bool advance_theme_pictures();

    // --- Loading, shown and stopped ---------------------------------------------------

    // Whether a tab's page is still coming: a load asked for and not begun,
    // a document on its way, or — the page there and shown — the pictures
    // and fonts it waits for. A page in an engine says so itself.
    bool tab_loading(Tab const& tab) const;

    bool front_loading() const;

    // A loading tab's ring turns once in four fifths of a second.
    static constexpr double spinner_step_ms = 50;
    int spinner_phase() const
    {
        return static_cast<int>(static_cast<long long>(std::max(0.0, script_now()) / spinner_step_ms) % spinner_phases);
    }

    // Which tabs are loading, and — while any is and the window can be seen
    // — the step their rings are at: what the strip and the Reload button
    // are drawn from, so that they are drawn again when it has changed.
    std::string loading_signature() const;

    bool advance_loading();

    std::optional<double> next_loading_ms() const;

    // The reader's Stop: what is on its way to the tab is let go of — a load
    // asked for, a document coming, the pictures and fonts a page still
    // waits for — and the tab stays on what it shows.
    void stop_loading(std::size_t tab_index);

    // The Reload button is the Stop button while the page in front loads.
    void reload_or_stop();

    // --- The caret's blink ------------------------------------------------------------

    // A key or a button: the caret shows, steady, from now.
    void caret_rests();

    // A caret is being drawn by this Browser: the address bar's, the find
    // bar's or the palette's, or a page's field or editor that has the focus.
    bool caret_displayed();

    // The phase now: shown while blinking is off, while the window is not
    // the one in front (a caret is not drawn at all then — see caret_shown),
    // and once the blink has rested.
    bool caret_phase_shown() const;

    // Whether a caret is drawn in this picture: not in a window behind
    // another (as in every browser), else as the blink has it.
    bool caret_shown();

    std::optional<double> next_caret_flip_ms();

    // The loop woke: a caret whose phase has turned is drawn again.
    bool advance_caret();

    // The time the planes of the page in front are shown at (ScrollPicture::
    // planes): the page's own frame while the page keeps up, so that they
    // stand where the page itself would paint them; the clock's once the
    // page has fallen two frames behind — its thread is kept — so that they
    // go on moving. None when the page in front has none that still move.
    std::optional<double> planes_time() const;
    bool planes_move(double at_ms) const;
    // The planes' next frame, when the time they are shown at has moved.
    bool advance_planes();

    // The tab whose moving pictures were last played, to tell when another
    // takes its place or none does. Compared and never read through.
    Tab const* moving_live = nullptr;
    // A host that keeps the clock itself said it jumped (Browser::clock_moved):
    // the page's compositor is told to look at its layers again.
    bool clock_jumped = false;
    // The frames the pages' moving pictures have gone on to, counted where
    // each is taken (the page's thread, or its compositor's): the shell's
    // own and every one of its pages' engines count into the same number.
    std::shared_ptr<std::atomic<std::uint64_t>> moving_frames = std::make_shared<std::atomic<std::uint64_t>>(0);

    // The view a page's moving pictures are looked for in, as it is now.
    Tab::MovingView moving_view_now(Tab const& tab) const
    {
        return { tab.scroll_y, tab.laid_out_height, profile.relayouts, tab.moving.size() };
    }

    // Whether the page in front has pictures to play at all: a page that is
    // shown, in a window somebody can see.
    Tab const* tab_with_moving_pictures() const;

    // Whether a page's moving pictures can be shown apart from its painting:
    // a page on a thread of its own has a compositor to show them (the one
    // its videos are shown by).
    bool pictures_shown_apart() const { return engine_self != nullptr && engine_self->threaded && video_layers; }

    // The clock a picture shown apart is played by: this shell's, read from
    // the compositor's thread.
    std::function<double()> clock_for_layers() const
    {
        return clock ? clock : std::function<double()>([] { return wall_ms(); });
    }

    // The layers a tab's painting leaves open, after its moving pictures'
    // share of them changed: the videos' stay as they are, and the page is
    // painted again, whole.
    void settle_moving_layers(Tab& tab);

    // After a painting of the page: a moving picture that was to be shown
    // apart and that the painting could not leave a place for goes back to
    // the page, and so does one laid by a placement of its own (it stands on
    // what was painted under it) where another picture shown apart shares
    // part of its place.
    void settle_refused_layers(Tab& tab);

    // The animated pictures of the page in front. One that the page shows
    // as an <img> or a background — whole, tiled, faded or through a
    // transform — is shown apart from the page's painting, as a video is:
    // the page paints its place open once, and the page's compositor puts
    // each frame there, so a frame costs this thread nothing. (A small one
    // that is not simply an opaque rectangle stays the page's, unless
    // something else on it is shown apart: a page with layers is painted
    // as one picture, which costs a page that scrolls more than a small
    // picture does.) Any other takes its frames here: each a new
    // bitmap that the boxes showing the last one are handed where they
    // stand, so a frame costs a paint of the bands the picture lies in and
    // no layout. Neither plays out of view, in a tab not shown or in a
    // window nobody can see; each goes on from the frame it had.
    static constexpr float least_laid_area = 200 * 200;
    bool advance_page_pictures();

    std::optional<double> next_page_picture_ms() const;

    // The progress bars of the page in front that do not say how far they
    // are: their piece goes to and fro in the boxes where they stand, while
    // one is in view of somebody who has not asked for less motion. No
    // layout is made for it; a frame with one in it is painted again.
    static constexpr double busy_round_ms = 2400;
    static constexpr double busy_step_ms = 1000.0 / 60;
    static void gather_busy_frames(DrawnFrames const& frames, std::vector<dom::Element const*>& out);
    float busy_place() const;
    // Whether one of a layout's bars is between two heights of it.
    static bool busy_bar_between(std::vector<layout::Fragment*> const& bars, float top, float bottom);
    static bool busy_bars_in_view(Tab& tab);
    static bool busy_frame_in_view(std::vector<FrameStep> const& chain, float top, float bottom);
    // The bars put at a place; true when that moved any.
    bool put_busy_bars(Tab& tab, float place);
    Tab* tab_with_busy_bars();
    std::optional<double> next_busy_bar_ms();
    bool advance_busy_bars();

    bool advance_clockwork();

    std::optional<double> next_clockwork_ms();

    std::optional<double> next_theme_frame_ms() const;

    // A surface's pictures as they lie over `area` — the header, from the
    // window's top left — at this scale, back to front: each held where
    // its theme holds it and repeated from there as it says. Laid out when
    // first asked for and again when the area or the scale has changed;
    // null for a surface with no pictures.
    Bitmap const* laid_pictures(ThemeLayers& surface, Rect const& area);

    // A surface's pictures shown through `clip` — and, for a tab, through
    // the rows of its rounded shape, so that they land on the pixels the
    // tab's own fill takes and on no other.
    void paint_pictures(ThemeLayers& surface, Rect const& area, std::vector<Rect> const& through);

    // --- Menus ---------------------------------------------------------------------

    int menu_row_height() const { return static_cast<int>(theme.font_size * 2); }
    int menu_separator_height() const { return theme.padding + theme.border_width; }
    // The strips of a menu that is scrolled (MenuBox::scroll_up), and how
    // it goes while the pointer rests on one: a row at every step.
    int menu_scroll_strip_height() const { return static_cast<int>(theme.font_size * 1.25f); }
    static constexpr double menu_scroll_step_ms = 45;
    std::optional<double> menu_scroll_from; // when the last row went by, or the pointer came to rest
    int menu_scroll_pixels = 0; // of a finger's scrolling, not yet a row
    bool menu_scroll_rests() const;
    std::optional<double> next_menu_scroll_ms() const;
    bool advance_menu_scroll();
    // The room between a menu's edge and its rows: a menu opens with its
    // corner at the pointer, and the pointer must not be on an item then.
    int menu_inset() const { return std::max(3, theme.padding / 2 + theme.border_width); }

    // An open menu's box and its rows. The outermost hangs from its corner
    // — its far corner, when it is aligned to its right — and goes to the
    // pointer's other side where the window leaves it no room; a submenu
    // hangs beside the row that opened it, on whichever side has room. A
    // window too short for every row shows the rows it has room for.
    MenuBox lay_out_menu(MenuLevel const& level, MenuBox const* parent, MenuBox const* grandparent = nullptr) const;

    // A separator divides two groups of items: one at either end, or a
    // second in a row, divides nothing and is dropped.
    static void tidy_menu(std::vector<MenuItem>& items);

    void open_menu(std::vector<MenuItem> items, int x, int y, bool right_aligned = false);

    void close_menus();

    // The last row a menu scrolls to as its first: the one from which on the
    // rest of them fit.
    std::size_t last_first_row(MenuLevel const& level, MenuBox const& box) const;

    // Scrolls a long menu by rows; true when it moved.
    bool scroll_menu(std::size_t at, int rows);

    // The highlighted row of the deepest menu brought into view.
    void show_highlighted_row();

    // The next item that can be chosen after `from` — before it, going
    // backwards — round the ends; from nowhere, the first or the last.
    static std::optional<std::size_t> next_choosable(std::vector<MenuItem> const& items,
        std::optional<std::size_t> from, bool forwards);

    // The submenu of an item, open beside it; whatever was open deeper
    // than the item's own menu closes first.
    void open_submenu(std::size_t level, std::size_t index, bool highlight_first);

    // An item chosen: its submenu opens, or the menus close and it runs —
    // in that order, since what it does may open a menu of its own.
    void choose_menu_item_at(std::size_t level, std::size_t index, bool by_keyboard);

    bool choose_menu_item(std::string const& label);

    std::string menu_text() const;

    // The pointer highlights the item it is over and opens that item's
    // submenu, closing any other — unless it is on its way to the submenu
    // already open and only crossing the rows between: a move that goes
    // mostly towards that submenu leaves things as they are.
    void follow_pointer_in_menus(int from_x, int from_y);

    // A key while a menu is open: every one of them is the menu's.
    void menu_key(KeyEvent const& key);

    // A letter typed at a menu goes to the next item that begins with it.
    void menu_letter(char32_t code_point);

    // The items every menu builds from.
    static MenuItem menu_item(std::string label, std::string shortcut, std::function<void()> run, bool enabled = true);

    bool can_view_source() const;

    void view_source();

    // A tab in each container, the default first: what "new container
    // tab" and "open link in new container tab" open into.
    std::vector<MenuItem> container_items(std::function<void(std::string const&)> const& open_in) const;

    // The picture box under a page point.
    static dom::Element const* hit_picture(layout::Fragment const& fragment, float x, float y);

    // The picture under a window point — an <img>'s, in the page or in a
    // frame — by the URL the page chose for it.
    std::optional<net::Url> picture_under(int x, int y);

    // The extension a picture's bytes ask for, by what they begin with;
    // none when they are no format known here.
    static std::string picture_extension(std::vector<std::uint8_t> const& bytes);

    // A picture saved to the downloads folder, as a download is: fetched
    // as the page fetched it, which the cache answers.
    void save_picture(net::Url const& url);

    // The page hears a right click at a window point — `mousedown`, then
    // `contextmenu`, in the document the point is in — and answers whether
    // the shell's menu may show: preventing the default keeps it away.
    bool page_allows_menu(Tab& tab, int x, int y);

    // --- webNavigation ----------------------------------------------------------
    // What extensions that follow navigation are told of a tab's own
    // document and of those in its frames: that one is on its way
    // (onBeforeNavigate, as it is asked for), that it is there
    // (onCommitted), read (onDOMContentLoaded) and loaded (onCompleted), or
    // that it did not come (onErrorOccurred); and of an address that
    // changes with the document staying. Told where the page runs.

    // A document as extensions name it: 32 digits no one can guess.
    static std::string new_document_id();

    // Which of a tab's documents an event is about: its frame's number (0
    // for the tab's own), the frame's that one is in, and both documents.
    struct NavigationSpot {
        std::uint64_t frame = 0;
        std::int64_t parent = -1;
        std::string document = {}; // empty while there is none yet
        std::string parent_document = {};
    };
    NavigationSpot navigation_spot(Tab& tab, dom::Element const* holder);

    // How a failed load is put in the words each browser has for it.
    static std::string navigation_error(net::Url const& url, std::string const& error, bool chrome);

    // One event, to each extension that has the permission to follow
    // navigation and works in the tab. `more` makes the rest of the
    // event's fields, given whether the extension is one of Chrome's.
    void tell_navigation(Tab& tab, std::string_view name, net::Url const& url, NavigationSpot const& spot,
        std::function<std::string(bool chrome)> const& more = {});
    // The process a page is in is no one's to know of here: a number for a
    // page there is, and -1 for one there is none of.
    static std::string in_process(bool chrome, bool there) { return chrome ? std::string(",\"processId\":") + (there ? "1" : "-1") : std::string(); }

    void tell_navigation_begins(Tab& tab, dom::Element const* holder, net::Url const& url);
    void tell_navigation_failed(Tab& tab, net::Url const& url, NavigationSpot const& spot, std::string const& error, bool there = false);
    // The three events that say how the address was come to: onCommitted,
    // onHistoryStateUpdated and onReferenceFragmentUpdated.
    void tell_navigation_arrived(Tab& tab, std::string_view name, net::Url const& url, NavigationSpot const& spot, std::string const& transition,
        std::vector<std::string_view> const& qualifiers);
    void tell_document_there(Tab& tab, std::string_view name, net::Url const& url, NavigationSpot const& spot)
    {
        tell_navigation(tab, name, url, spot, [](bool chrome) { return in_process(chrome, true); });
    }

    // A load of the tab's own that is now on its way, told of as it is
    // asked for. One already on its way gives way to it.
    void navigation_begins(Tab& tab, Pending const& load);
    // One that comes to nothing: stopped, given up for another, or turned
    // out to be a file.
    void navigation_dropped(Tab& tab, bool for_another = false);
    // The tab's document is made, and none of its scripts has run: it has
    // arrived, or it is the page that says why it did not.
    void navigation_arrived(Tab& tab);
    void navigation_read(Tab& tab) { tell_of_document(tab, "onDOMContentLoaded"); }
    void navigation_completed(Tab& tab);
    void tell_of_document(Tab& tab, std::string_view name);
    // The address changed and the document stayed: to a place in the page,
    // or by the page's word (history.pushState).
    void address_changed(Tab& tab, net::Url const& before, net::Url const& now, bool to_a_place);
    // A tab a page had opened, for an address: told of before that is gone to.
    void tell_navigation_target(Tab& from, Tab& opened, net::Url const& url);

    // The entries extensions have for a menu opened at this place
    // (ext/Menus.h), after the browser's own: an extension's one entry as a
    // row, its several under a row with its name, as both browsers show
    // them. On a page of the web, or a local file.
    void add_extension_rows(std::vector<MenuItem>& items, Tab& tab, ext::MenuPlace const& place);
    // The reader chose an extension's entry: the extension's background and
    // pages are told which, with what the menu was opened on; and choosing
    // it lets the extension onto this page, as pressing its button does.
    void extension_row_chosen(Tab& tab, asks::ExtensionRowChosen const& chosen);
    static line::Rows extension_rows(ext::Store& store, bool private_tab, asks::MenuPlace const& place);

    // The menu for what is at a window point of the content: a link, a
    // picture, a selection or a field each bring their items, the page its
    // own when none of them is there, and Inspect closes every one.
    // `regardless` is the reader's Shift: the menu shows whatever the page
    // said.
    void open_content_menu(int x, int y, bool regardless);

    void reload_tab(std::size_t index);

    // Every tab but one closes, from the far end so the indices hold.
    void close_other_tabs(std::size_t keep);

    void close_tabs_after(std::size_t index);

    // Whether "close the others" / "close those to the right" would close
    // anything: a tab that is not pinned, elsewhere than `index` / after it.
    bool closable_besides(std::size_t index, bool after_only) const;

    void open_tab_menu(std::size_t index, int x, int y);

    // The address bar's text, whole, to the clipboard and out of the bar.
    void cut_address();

    void open_address_menu(int x, int y);

    // The window's main menu, hung from its button's right end.
    void open_main_menu();

    // The menu the keyboard asks for — the Menu key, Shift+F10 — belongs
    // to whatever has the focus: the address bar, a field, else the page
    // at its top corner.
    void open_menu_by_keyboard();

    // A right click: the menu of what it landed on.
    void open_menu_at(int x, int y, bool regardless);

    // --- Input ---------------------------------------------------------------------

    // --- Selection ---------------------------------------------------------------------

    static void gather_runs(layout::Fragment const& fragment, std::vector<layout::TextRun const*>& out);

    // The code point offset in a run nearest to page x.
    static std::size_t offset_at(layout::TextRun const& run, float px);

    // The text position nearest to a page point: inside the run under it,
    // else the nearest run on its line, else the end of the nearest line
    // above, else the very start.
    static std::optional<TextPosition> position_at(std::vector<layout::TextRun const*> const& runs, float px, float py);

    // Whether a run's text can be selected (user-select, css-ui-4 §6.1).
    static bool selectable(layout::TextRun const& run) { return !run.style || run.style->selectable(); }

    // The runs of the outermost element around a run that is selected as a
    // whole (user-select: all), as a selection; none when the run is not in
    // one.
    static std::optional<Selection> whole_element_selection(std::vector<layout::TextRun const*> const& runs,
        css::StyleMap const& styles, std::size_t index);

    // The word at a position (UAX #29, as a text field's double press): over
    // the runs of its line together, so a word split between elements is
    // one word.
    static Selection word_selection(std::vector<layout::TextRun const*> const& runs, TextPosition at);

    // The paragraph around a run: the runs of the nearest element around it
    // that is not an inline box.
    static Selection paragraph_selection(std::vector<layout::TextRun const*> const& runs, css::StyleMap const& styles,
        std::size_t index);

    static std::pair<TextPosition, TextPosition> ordered(Selection const& selection);

    // The runs a tab's selection indexes: the frame's it is in, else the page's.
    static std::vector<layout::TextRun const*> const& runs_of(Tab const& tab);

    // The selected text: each run's slice, lines separated by newlines.
    static std::string selected_text(Tab const& tab);

    // A position one code point along, crossing into the next or previous
    // run past a run's ends.
    static TextPosition step(std::vector<layout::TextRun const*> const& runs, TextPosition position, int direction);

    // The position on the line above or below, at the same x.
    static std::optional<TextPosition> line_step(std::vector<layout::TextRun const*> const& runs, TextPosition position, int direction);

    // The first or last position on the line a position sits on.
    static TextPosition line_end(std::vector<layout::TextRun const*> const& runs, TextPosition position, bool end);

    // Drops the selection; a frame that showed it is painted again without it.
    void clear_selection(Tab& tab);

    // A selection begins under the pointer, in one document: the page's, or
    // the frame's the pointer is over.
    void start_selection(Tab& tab, int x, int y);

    void mouse_move(int x, int y);

    void mouse_up(int button);

    // The button comes up over the page (the engine's part): pointerup,
    // mouseup and the click, then what the click does — a control
    // pressed, a link followed — unless the page canceled the click. The realm that heard the press hears the
    // release, over nothing when the pointer has left it.
    void release_on_page(int button);

    // The link the reader's click or key was at, once the page's listeners
    // have had their say: the page says which it is (hooks.follow_link), so
    // it is the link that was clicked even when the page has taken it away
    // or put something else under the pointer since. Followed when the event
    // is over, since the tabs may move. With Ctrl it opens in a tab of its
    // own behind the page, with Shift in one in front of it.
    struct ClickedLink {
        net::Url url;
        std::string target;
        dom::Element const* frame = nullptr;
        bool ctrl = false;
        bool shift = false;
        std::string referrer = {};
    };
    std::optional<ClickedLink> clicked_link;
    void follow_clicked_link();

    void select_all_text(Tab& tab);

    // Shift with an arrow, Home or End: the focus moves, the anchor stays.
    bool extend_selection(Tab& tab, KeyEvent const& key);

    // --- Rich text editing -------------------------------------------------------------
    //
    // An editing host with the focus (contenteditable, designMode) is edited
    // through the document's own selection, which is the truth: the reader's
    // keys become edits the page hears (Realm::edit), the caret is drawn
    // where that selection's focus is, and the run-based selection the
    // window paints and copies from is made from it. ⛔ The page's document
    // only: an editor inside a frame is not edited yet.

    struct EditingFocus {
        bindings::Realm* realm = nullptr;
        dom::Element* host = nullptr;
        // The container of the frame whose document holds the host (an
        // editor in an iframe, a designMode document); null for the page's.
        dom::Element const* frame = nullptr;
    };

    // Where an editing host's document is laid out: its text runs and its
    // fragment tree, in its own coordinates, and where that document's
    // origin is on the page (a frame's cell, less the frame's scrolling).
    struct EditingSurface {
        std::vector<layout::TextRun const*> const* runs = nullptr;
        layout::Fragment const* root = nullptr;
        float x = 0;
        float y = 0;
        FrameView* view = nullptr;
    };
    std::optional<EditingSurface> surface_of(Tab& tab, dom::Element const* container);

    // The chords a page never hears, as in every browser: the window's own
    // tabs and windows.
    static bool reserved_chord(KeyEvent const& key);

    std::optional<EditingFocus> editing_focus(Tab& tab);

    // A node's data counted both ways: UTF-16 code units (the DOM's
    // offsets) and code points (a run's characters).
    static std::uint32_t code_points_in(std::string const& utf8, std::uint32_t units);
    static std::uint32_t units_in(std::string const& utf8, std::uint32_t points);
    static std::string const& data_of(dom::Node const& node)
    {
        return static_cast<dom::Text const&>(node).data;
    }

    // The place in the document a position in the page's text is.
    static std::optional<std::pair<dom::Node*, std::uint32_t>> dom_point_of(std::vector<layout::TextRun const*> const& runs,
        TextPosition position);

    // The position in the page's text a place in the document is: in the run
    // drawn from that character of the node; for a place between nodes, the
    // start of the first run after it, or the end of the last before it.
    static std::optional<TextPosition> text_position_of(std::vector<layout::TextRun const*> const& runs, dom::Node const& node,
        std::uint32_t offset);

    static float resolved(css::LengthPercent const& length, float basis);

    // Where the caret stands for a place in the document, in page
    // coordinates: beside the character of the run it is in, or — on a line
    // with no text, an empty paragraph or the line a <br> began — at the
    // start of that line in its block.
    struct CaretBox {
        float x = 0;
        float top = 0;
        float height = 0;
        Color color;
    };

    std::optional<CaretBox> caret_box(Tab& tab, dom::Node& node, std::uint32_t offset)
    {
        return caret_box(EditingSurface { &tab.runs, &tab.layout.root, 0, 0, nullptr }, node, offset);
    }

    // The caret's box in the surface's document's own coordinates.
    static std::optional<CaretBox> caret_box(EditingSurface const& surface, dom::Node& node, std::uint32_t offset);

    // The document's selection made the window's: the run positions of its
    // anchor and focus, when both are drawn.
    void pull_selection(Tab& tab);

    // An editor in a frame: its document's selection made the window's, in
    // the frame's runs, the frame drawn again with its bands.
    void pull_frame_selection(Tab& tab, EditingFocus const& editing);

    // The window's selection given to the document, so that the page's
    // getSelection() is what the reader selected.
    void push_selection(Tab& tab);

    // A press in an editing host: the host takes the focus and the caret
    // goes to the place under the pointer (Shift: the selection reaches it).
    // A drag from there selects, as on any text.
    bool press_in_editing_host(Tab& tab, dom::Element const& target, int x, int y, bool shift);

    // A press in an editor inside a frame: the frame's document takes the
    // caret where the frame's text is under the pointer.
    bool press_in_frame_editing_host(Tab& tab, dom::Element const& target, int x, int y, bool shift);

    // Moves the caret (or with Shift the selection's focus) by a key, over
    // the page's text as it is laid out.
    bool move_in_editing_host(Tab& tab, EditingFocus const& editing, KeyEvent const& key);

    // The caret kept in sight as it moves: every box that scrolls around it
    // — the editor's own, when it is one — and then the page, moved the
    // least that shows it, as every browser does while one types.
    void reveal_caret(Tab& tab, EditingFocus const& editing);

    // An edit made and shown: the page's listeners have run, its layout is
    // made again, the selection drawn from the document's and the caret
    // brought into sight.
    void edited(Tab& tab);

    // --- Drag and drop (HTML §6.11.5) -------------------------------------------------

    // What a press at a window point would drag, if anything.
    std::optional<DragCandidate> drag_candidate_at(Tab& tab, int x, int y);

    // A document's body element, if it has one.
    static dom::Element* body_of(dom::Document& document);

    // Whether a position found under a point is on that run's own line (a
    // point past a line's end finds the end, which is no press "in" it).
    static bool run_contains(std::vector<layout::TextRun const*> const& runs, TextPosition at, float x, float y);

    // The press became a drag: dragstart, and the press itself is over.
    bool begin_drag();

    // The pointer moved with something dragged (HTML §6.11.5's "drag-and-
    // drop processing model" steps for a move): drag at the source, then
    // dragenter and dragleave as the element under the pointer changes,
    // then dragover, which decides what a drop here would do.
    void drag_moved(int x, int y);

    // Where in an editing host a drop at a window point puts its text.
    std::optional<std::pair<dom::Node*, std::uint32_t>> drop_point_at(Tab& tab, dom::Element& host, FrameView* view, int x, int y);

    // --- Drags from other programs -------------------------------------------------

    // The files a text/uri-list names that are on this machine (RFC 2483:
    // a line each, # lines comments).
    static std::vector<dom::forms::ChosenFile> files_of_uri_list(std::string const& list);

    // The shell: a drag from another program enters the window. What it
    // offers is named as pages know formats (text, markup, links), its files
    // read from its list of them now, so the page sees "Files" as it moves.
    void os_drag_enter(int x, int y, std::vector<std::string> const& offered, Browser::DragReader read, Browser::DragAnswer answer);

    // A link from another program over the bookmarks bar: the bookmarks' to
    // take, and the window is told a drop there copies it. True while so.
    bool os_link_over_bookmarks(int x, int y);

    // The page: the drag begins here (no dragstart: its source is not here).
    void page_drag_enter(int x, int y, std::vector<std::string> const& formats, std::vector<dom::forms::ChosenFile> const& files);

    void page_drag_move(int x, int y);

    void page_drag_leave();

    // The page's answer to what a drop here would do, to the shell's window
    // (through the shell when this is an engine).
    void tell_drag_answer();

    void os_drag_answer(std::string const& operation);

    // The shell: the drop. What the drag carries is read from its program
    // now, given to the page, and the page drops it.
    bool os_drag_drop(int x, int y);

    bool page_drag_drop(int x, int y, std::vector<std::pair<std::string, std::string>> data);

    // A path as a file: URL's path, every byte that is not unreserved or a
    // slash written %XX.
    static std::string percent_encode_path(std::string const& path);

    void os_drag_leave();

    void os_drag_move(int x, int y);

    std::shared_ptr<platform::FileAtHand const> dropped_file_to_open;
    bool last_drop_taken = false; // the page took what was last dropped on it from outside
    std::string last_drop_operation;

    // A text field a drop may go into: one that can be typed in.
    static dom::Element const* droppable_field(dom::Element const& element);

    // A drop into a text field (HTML §6.11.5's default action, Input Events):
    // when the text moves, it leaves its place first (deleteByDrag, in the
    // field or the editor it came from), then it goes in at the drop point
    // (insertFromDrop), selected, with the focus.
    void drop_into_field(Tab& tab, DragOperation const& op, std::vector<std::pair<std::string, std::string>> const& data, bool move);

    // The button came up with something dragged: drop where the drag
    // stands (the page's, else into an editor by default), then dragend.
    void finish_drag();

    // The page's drag has left the window: dragleave where it stood, and it
    // is the desktop's from here (its formats from the drag data store, its
    // effects from effectAllowed), until drag_out_finished.
    void drag_left_window();

    // The shell hands it to the window; a window that cannot take it ends it
    // at once, with nothing done.
    void start_drag_out(platform::Window::DragOut const& out);

    // The desktop's word on it (DragOutEnded): told to the page whose drag
    // it was.
    void drag_out_ended(std::string const& effect);

    // The source's dragend with what was done; a move takes the text out of
    // the field or the editor it came from (deleteByDrag), as a drop in the
    // page would.
    void drag_out_finished(std::string const& effect);

    // Escape, or the page's drag event cancelled: dragleave where the drag
    // stood, and dragend with nothing done.
    void cancel_drag();

    // A key while an editing host has the focus; true when it took it.
    bool editing_key(Tab& tab, KeyEvent const& key);

    // A character typed while an editing host has the focus.
    bool type_into_editing_host(char32_t code_point);

    void copy_selection();

    // The clipboard's text typed into whatever has focus.
    void paste();

    void paste_content(platform::ClipboardContent const& pasted);

    // --- Devtools (BrowserDevtools.cpp) ----------------------------------------------

    enum class DevtoolsPane : std::uint8_t { Inspector, Console };
    enum class DevtoolsSide : std::uint8_t { Styles, Layout, Computed };
    enum class DevtoolsFocus : std::uint8_t { None, Tree, Search, Filter, Input };
    struct DevtoolsField {
        std::string text;
        std::size_t caret = 0; // bytes into it
        bool select_all = false;
    };
    struct Devtools {
        DevtoolsPane pane = DevtoolsPane::Inspector;
        DevtoolsSide side = DevtoolsSide::Styles;
        DevtoolsFocus focus = DevtoolsFocus::None; // what of the panel has the keyboard
        int height = 0; // as the reader dragged it, CSS px; 0 is the theme's
        bool resizing = false;
        int held = 0; // how far under the edge the drag took hold, so that the edge does not jump to the pointer
        bool picking = false; // the next press on the page inspects what is there
        dom::Node const* pointed = nullptr; // what the page shows an outline of: only while it is pointed at
        DevtoolsField search; // the tree's
        DevtoolsField filter; // the console's
        DevtoolsField input;
        std::vector<std::string> said; // the lines run, oldest first
        std::size_t said_at = 0;
        int tree_travel = 0; // px turned that made no whole line yet
        int styles_scroll = 0, styles_reach = 0;
        int side_scroll = 0, side_reach = 0;
        int console_back = 0, console_reach = 0; // px up from the last line
    };
    Devtools devtools;

    enum class TreeInk : std::uint8_t { Mark, Tag, Attribute, Value, Words, Quiet };
    struct TreeLine {
        int depth;
        dom::Node const* node;
        std::vector<std::pair<std::string, TreeInk>> parts;
        bool holds; // it has lines of its own, shown or folded away
        bool open;
        bool closes; // the closing tag of an element that is open
    };
    // What a point of the panel is.
    struct DevtoolsSpot {
        enum class What : std::uint8_t {
            Pick, Close, Pane, Side, WideSide, Search, Filter, Input, ClearConsole, ConsoleList, Line, Twisty, Crumb, Rules, SideBody,
        };
        Rect box;
        What what;
        std::size_t index = 0;
        dom::Node const* node = nullptr;
    };
    std::vector<DevtoolsSpot> devtools_spots; // as last laid out, the uppermost last
    struct DevtoolsPlaces {
        Rect tabs, tools, tree, crumbs, rules_head, rules, side_head, side, list, input;
        bool wide = false; // the rules in a column of their own
    };

    // The parts of a box as the page's outline and the panel's diagram color
    // them. They lie over a page, which no theme colors.
    static constexpr Color devtools_margin = Color::rgba(0xf2, 0x9a, 0x4a, 0x80);
    static constexpr Color devtools_border = Color::rgba(0xf5, 0xcf, 0x5a, 0x90);
    static constexpr Color devtools_padding = Color::rgba(0x7c, 0xc4, 0x7f, 0x80);
    static constexpr Color devtools_content = Color::rgba(0x6a, 0xa6, 0xf0, 0x80);

    // html and body are open until they are folded, all else the other way.
    static bool tree_open(Tab const& tab, dom::Element const& element);
    static void build_tree(Tab const& tab, dom::Node const& node, int depth, std::vector<TreeLine>& lines);
    std::vector<TreeLine> tree_lines(Tab const& tab) const;

    // The nearest element: the node itself, or a text node's parent.
    static dom::Element const* element_of(dom::Node const* node);
    // "tag#id.class.class" for the nearest element.
    static std::string node_summary(dom::Node const* node);
    static layout::Fragment const* fragment_for(layout::Fragment const& fragment, dom::Element const* target);
    static std::string number_text(float value);

    // Selects a node, opening what it is in and keeping its line in view.
    void inspect(Tab& tab, dom::Node const* node);
    void inspect_body(Tab& tab);
    void inspect_page_point(Tab& tab, float px, float py);
    // The press that ends picking: the element under a window point.
    void pick_at(Tab& tab, int x, int y);
    // The pointer moved: what it is over, on the page while picking or in
    // the tree, is outlined on the page.
    void point_devtools(int x, int y);
    void start_picking();

    int devtools_px(int css) const;
    int devtools_row() const;
    int devtools_height_in(int content_height) const;
    DevtoolsPlaces devtools_places(Rect const& panel) const;
    // Lays the panel out into devtools_spots, drawing it when `onto` is given.
    void lay_out_devtools(Bitmap* onto);
    std::optional<DevtoolsSpot> devtools_spot(int x, int y);
    void paint_devtools_overlay(Bitmap& page, Tab const& tab);
    std::vector<std::size_t> console_shown(Tab const& tab) const;
    std::vector<dom::Element const*> devtools_matches(Tab const& tab) const;
    void devtools_search_step(Tab& tab, int by);

    void press_devtools(int x, int y);
    void drag_devtools(int y);
    void scroll_devtools(int x, int y, int delta);
    DevtoolsField* devtools_field(); // the one being typed in
    bool type_into_devtools(std::string_view text);
    bool devtools_key(KeyEvent const& key);
    void run_console_input(Tab& tab);

    void toggle_devtools() { set_devtools(!devtools_open); }

    // The panel is the window's: open over every tab's page, or over none.
    // Where the pages are in engines each draws it under its own page, the
    // shell that keeps the chrome says which way it is, and a page that
    // opens it (Inspect, in its own menu) says so to the shell.
    void set_devtools(bool open);
    // Its height and the pane shown, told to the shell and the other pages.
    void share_devtools();

    // --- Keyboard link-hints ---------------------------------------------------------

    // A label on every link with a run in view, in reading order, from a
    // home-row alphabet with as many letters as the count needs.
    void start_hints(Tab& tab);

    void stop_hints();

    // A letter narrows the labels; the full label follows its link; a
    // letter no label starts with begins again; Escape puts them away.
    void hint_key(KeyEvent const& key);

    // --- Reader mode -----------------------------------------------------------------

    // A page fetched from the web, a file or a data: URL can be read; the
    // shell's own pages cannot. A reader page can always be left.
    bool reader_available() const;

    // Into reader mode for the current page, or back out of it.
    void toggle_reader();

    // --- Find in page ----------------------------------------------------------------

    // A translucent band over the runs between two positions.
    // Translucent bands over a stretch of runs, on a picture of the document
    // seen from `scroll_y` down.
    // `selection` leaves out text the page made unselectable (user-select:
    // none); a find band covers every match.
    static void paint_bands(Bitmap& content, std::vector<layout::TextRun const*> const& runs, TextPosition start,
        TextPosition end, Color color, float scroll_y, bool selection = false);

    // A line under the text between two positions (an input method's
    // composing text), just under the baseline.
    static void paint_underlines(Bitmap& content, std::vector<layout::TextRun const*> const& runs, TextPosition start, TextPosition end,
        Color color, float offset_x, float scroll_y, int thickness);

    static void paint_bands(Bitmap& content, Tab const& tab, TextPosition start, TextPosition end, Color color,
        bool selection = false);

    // The editing keys the find box takes — Backspace, Delete, Left, Right,
    // Home, End — over a UTF-8 string with a byte caret and a select-all
    // flag. True when the key was one of those.
    static bool edit_text(std::string& text, std::size_t& caret, bool& select_all, KeyEvent const& key);

    // ASCII letters folded to lowercase; everything else as it is.
    static std::u32string folded(std::u32string_view text);

    // Every occurrence of the query in the tab's text, line by line; the
    // current match keeps its place while it still exists.
    void update_matches(Tab& tab);

    // Scrolls so the current match's line is in view.
    void scroll_to_match(Tab& tab);

    void focus_find(bool select_everything);

    void blur_find();

    void open_find();

    void close_find();

    void find_step(int direction);

    void refind();

    void edit_find(KeyEvent const& key);

    void type_into_find(char32_t code_point);

    std::string find_status(Tab const& tab) const;

    // --- Forms -----------------------------------------------------------------------

    Tab* tab_with_focused_control();

    layout::ControlState& state_of(Tab& tab, dom::Element const& control)
    {
        return tab.controls.states[&control];
    }

    // A control's checkedness or value changed: what :checked,
    // :placeholder-shown and the validity states read of it.
    static void restyle_control(dom::Element const& control);

    // A control's typed value changed: styled again only where the page's
    // selectors read values, so a keystroke elsewhere styles nothing.
    static void restyle_value(Tab& tab, dom::Element const& control);

    // The control with the focus, told to its document too (it may be a
    // frame's): :focus, :focus-within and :focus-visible follow it.
    // A text control the reader edited and has now left, or pressed Enter
    // in: its change event, when its value is not what it was before the
    // edits (HTML §4.10.5.5 — the reader has committed the change).
    void commit_text_change(Tab& tab);

    void focus_control(Tab& tab, dom::Element const* control, bool visible);

    static std::string utf8_of(std::u32string const& text);

    // Puts the caret at the end of a text control's value (a script's
    // "focus" verb, as typing would find it).
    void caret_to_end(Tab& tab, dom::Element const& control);

    // --- File inputs (HTML §4.10.5.1.18) -------------------------------------------------

    // What a file input asks the chooser for: one file or several, a folder
    // (webkitdirectory), and the filters its accept attribute names — each
    // type or extension a filter of its own, and all of them together first.
    static platform::FileChoice file_choice_for(dom::Element const& control);

    // A file input pressed (or its showPicker(), or a script's click() in a
    // user activation): the desktop's chooser, the shell's to open. One at a
    // time, as in every engine.
    void choose_files(Tab& tab, dom::Element const& control);

    // Asked of the shell, or done where this is it.
    void offer_open_pages(std::size_t tab); // to the settings page there, as home pages
    void ask_for_files(std::size_t tab, asks::ChooseFiles const& asked);
    void open_file_chooser(std::size_t tab, asks::ChooseFiles const& asked);
    static platform::FileChoice choice_of(asks::ChooseFiles const& asked);
    // Where a path chosen for one of the browser's own pages is sent.
    static std::string chosen_address(asks::ChooseFiles::For what, std::string const& path);

    // Where the reader's settings have each file's place asked for, a
    // download that has begun has the desktop's save chooser opened for it,
    // at the name it would have had, while it goes on arriving: the place
    // chosen is where it is put when it is whole (ui/DownloadManager.h), and
    // a chooser closed with nothing chosen gives the download up. On a
    // desktop with no chooser the file goes to the downloads folder as ever.
    void ask_where_to_save(std::uint64_t id);

    void open_next_save_chooser();

    // The shell hears the chooser: the files go to the input's page (its
    // engine's, when it has one).
    bool hear_chooser();

    // Whether an element is still in one of a tab's documents (compared by
    // address alone: a control the chooser was opened for may be gone).
    // The chooser's answer at the page (§4.10.5.1.18 "update the file
    // selection"): the files chosen — input, then change, when they differ
    // from what there was — or cancel, when the reader chose none.
    // What the paths the reader chose come to: a folder is the files under
    // it. Reads the disk: off the window's thread where there is a folder.
    struct FilesFound {
        std::vector<dom::forms::ChosenFile> files;
        std::vector<std::string> unreadable; // their names
    };
    static FilesFound files_at(std::vector<std::string> const& paths);
    // How many folders are being looked through for a page.
    std::shared_ptr<std::atomic<int>> folders_being_read = std::make_shared<std::atomic<int>>(0);
    static news::FilesChosen files_told(std::uint64_t number, FilesFound const& found, chosen::Given& given);
    std::vector<dom::forms::ChosenFile> files_taken(std::vector<chosen::File> told) const; // in the page
    void files_chosen(dom::Element const* control, FilesFound found);
    void files_answered(std::uint64_t number, std::optional<FilesFound> found);

    // A chosen file as the file system has it now.
    static dom::forms::ChosenFile chosen_file(std::string const& path);
    static bool can_be_read(std::string const& path); // a folder, or a file that opens

    // --- Text fields: the selection, typing, the clipboard ----------------------------

    // A text control's value as the reader edits it, in code points.
    std::u32string field_text(Tab& tab, dom::Element const& control)
    {
        return decode_utf8(layout::control_value(control, &tab.controls));
    }

    dom::forms::TextSelection field_selection(Tab& tab, dom::Element const& control);

    // A selection the reader made (a key, the pointer): kept, the page told —
    // selectionchange, and select when text is selected and `tell_select` —
    // and the control laid out again.
    void set_field_selection(Tab& tab, dom::Element const& control, dom::forms::TextSelection selection, bool tell_select = true,
        bool keep_goal = false);

    // Ctrl+A in a field: the whole of its value selected.
    void select_all_in_control(Tab& tab);

    // Whether a text control's words are checked (HTML §6.8.4): its
    // spellcheck attribute, or the nearest ancestor's; by default a
    // textarea's and a text or search field's — not a password's, an
    // address's or a number's.
    static bool spell_checked(dom::Element const& control);

    // The control's misspelled words found again (its value changed, or it
    // took the focus, or the dictionary came).
    void spell_check_control(Tab& tab, dom::Element const& control);

    // The rows every editable place's menu ends with, as Firefox has them:
    // whether words are checked at all, and the language they are checked in
    // (a submenu of the dictionaries there are).
    void add_spelling_rows(std::vector<MenuItem>& items);

    // Every field and editor is checked again (and the dictionary watched
    // for, should a new language be on its way).
    void spelling_changed();

    // Whether a rich editor's words are checked (HTML §6.8.4): by default
    // yes, unless the host or an element above it says spellcheck=false.
    static bool editor_spell_checked(dom::Element const& host);

    // Elements a word may run on through (it is cut at any other: a
    // paragraph, a list item, a line break).
    static bool runs_inline(dom::Element const& element);

    static std::uint32_t utf16_units_of(std::u32string_view text);

    // The rich editor with the focus, its words checked again if what they
    // were found for has moved: its text read as one (cut at its blocks),
    // the dictionary's misspellings mapped back to the nodes — less the word
    // the caret is in, which is being written yet. True when they changed.
    bool refresh_editor_spelling(Tab& tab);

    // The spell checker's red wave under the text between two positions.
    static void paint_waves(Bitmap& content, std::vector<layout::TextRun const*> const& runs, TextPosition start, TextPosition end,
        float offset_x, float scroll_y, float scale);

    // The dictionary came while a field had the focus: its words are checked.
    void hear_spell();

    // The maxlength the reader's typing stops at, in UTF-16 code units.
    static std::optional<std::size_t> max_length_of(dom::Element const& control);

    // An edit of a text control by the reader (Input Events §4): beforeinput
    // at the control, which the page may cancel; [start, end) replaced by
    // `with` — an insertion cut to the maxlength — and the caret after it,
    // or what was put in selected; then input. False when nothing changed.
    bool field_edit(Tab& tab, dom::Element const& control, std::string_view input_type, std::size_t start, std::size_t end,
        std::u32string with, bool select_inserted = false);

    // What is in a text control is the reader's, and a value or none yet.
    static void note_reader_input(dom::Element const& control, std::string const& text);

    // Ctrl+Z and Ctrl+Y in a text control: the value and selection before
    // the last edit (historyUndo), or after the one undone (historyRedo).
    void field_history(Tab& tab, dom::Element const& control, bool undo);

    // The focused text control's box as laid out, and where its layout's
    // coordinates are in the window (the frame it is in moved by where that
    // frame's document stands).
    struct FieldBox {
        layout::Fragment const* fragment = nullptr;
        float ox = 0;
        float oy = 0;
    };
    std::optional<FieldBox> field_box(Tab& tab, dom::Element const& control);

    // The window point in a field's layout coordinates.
    std::pair<float, float> field_point(Tab& tab, FieldBox const& box, int x, int y);

    // The boundary of a shown line nearest a layout x.
    static std::size_t nearest_stop(layout::Fragment::ControlBox::TextLine const& line, float x);

    // Where in a focused field's value a window point falls: the line under
    // it (the first or last shown when it is above or below them), the
    // boundary nearest it there.
    std::optional<std::size_t> field_index_at(Tab& tab, dom::Element const& control, int x, int y);

    // Where a caret at a value index of a field stands, in the window: its
    // x and the top and height of its line (stops where it has them, its
    // run measured where not).
    std::optional<Rect> field_caret_rect(Tab& tab, dom::Element const& control, std::size_t at);

    // Whether a window point is on a focused field's selected text.
    bool on_field_selection(Tab& tab, dom::Element const& control, int x, int y);

    // The shown line a value index is on (an index at a soft wrap belongs
    // to the line it starts), or null when it is scrolled out of view.
    static layout::Fragment::ControlBox::TextLine const* line_holding(layout::Fragment::ControlBox const& box, std::size_t at);

    // A textarea's caret moved a line up or down, at the column it started
    // from; past the first line it goes to the start, past the last to the
    // end. A line scrolled out of view is scrolled into it first.
    std::size_t field_line_move(Tab& tab, dom::Element const& control, std::size_t at, bool up);

    // Home and End in a textarea: the shown line's start and end.
    std::size_t field_line_edge(Tab& tab, dom::Element const& control, std::size_t at, bool end);

    // A key in a focused text control: the caret and selection moved, text
    // deleted, a line break put in, the history stepped. True when it was
    // the control's.
    bool field_key(Tab& tab, dom::Element const& control, KeyEvent const& key);

    // Text put into a field by the reader — typed, pasted, dropped: in place
    // of the selection. A single-line field takes line breaks as spaces, as
    // a paste into one does in every engine.
    bool field_insert(Tab& tab, dom::Element const& control, std::u32string text, std::string_view input_type);

    // A field's selected text — not a password's: what Ctrl+C and Ctrl+X take.
    std::optional<std::string> selected_in_control(Tab& tab);

    // A field's selected text: copied, then taken out (deleteByCut).
    void cut_in_control();

    // A press in a text control (the first button): the focus, and the caret
    // where the pointer is — with Shift the selection taken to it; a second
    // press in a short while selects the word there, a third the line (a
    // textarea's) or all of it. A drag then takes the selection along until
    // the release.
    bool press_in_text_control(Tab& tab, int x, int y, bool shift);

    // The pointer moved with the button held after a press in a field: the
    // selection from where it began to where the pointer is, by the unit the
    // press chose (letters, words, lines).
    void drag_in_text_control(Tab& tab, int x, int y);

    // The release after a press in a field: select told, now the selection
    // is made.
    void end_text_control_drag(Tab& tab);

    void blur_control();

    // Enter in a field: the click on its form's default button, or the
    // form's submission where it has none (HTML §4.10.21.2).
    void submit_from(Tab& tab, dom::Element const& field);

    void fire_input_and_change(Tab& tab, dom::Element const& control);

    // --- Keyboard focus (HTML §6.6) ---------------------------------------------

    // The style an element of the tab was given: its document's, the
    // page's or a live frame's; null for one that has none.
    css::ComputedStyle const* style_in_tab(Tab& tab, dom::Element const& element);

    // The boxes a reader can scroll: a scroll container with a scrollbar's
    // way to what it hides (overflow auto or scroll on an axis it overflows),
    // the root and the body aside, whose scrolling is the page's.
    static void collect_scrollable(layout::Fragment const& fragment, std::unordered_set<dom::Element const*>& out);
    static void collect_scrollable_frames(DrawnFrames const& frames, std::unordered_set<dom::Element const*>& out);

    // What the focus rules (dom::focus) ask of a tab: each element's style,
    // the boxes that scroll, the documents of its live frames. The tab is
    // laid out as it stands first. The environment holds the tab and is
    // used before the tab changes.
    dom::focus::Environment focus_environment(Tab& tab);

    // Whether a node is still in the tab: in its document, a shadow tree of
    // it, or a live frame's document.
    static bool tab_holds_node(Tab const& tab, dom::Node const* wanted);

    // The tab's document has been replaced, and the one before it freed with
    // its frames' documents: the places the tab remembered in them are
    // dropped, so that none outlives the nodes it named. (A selection is
    // dropped by every layout; here it goes before the new document's
    // frames open.)
    void forget_page(Tab& tab);

    // A frame of the tab is closing, and these documents with it; they are
    // alive for this call and freed after it, so everything the tab keeps
    // into them is let go here and nothing reads a freed document later.
    // The focus that was inside falls to the viewport, each container up
    // the chain no longer its document's focused element, and Tab goes on
    // from the frame's container (HTML §6.6.3: the starting point moves up
    // when its node is removed). A view drawn from one of the documents
    // leaves the frames drawn, so no lookup finds it.
    void forget_documents(Tab& tab, dom::Element const& container, std::vector<dom::Document const*> const& gone);

    // Where Tab goes on from: the starting point while it is in the page
    // (set after the focus last moved: a move to a fragment leaves the
    // focused link behind), else the focused element, else the page's edge.
    dom::Node const* focus_origin(Tab& tab);

    // Tab and Shift+Tab (HTML §6.6.5): the next stop of the page's order,
    // into and out of its frames; past its last (first) the focus leaves
    // the page for the toolbar.
    void sequential_focus(Tab& tab, bool backward);

    // The focus put on an element from the keyboard: shown (:focus-visible),
    // brought into view, a text control's whole value selected as in every
    // engine.
    void focus_by_keyboard(Tab& tab, dom::Element const& element);

    // Scrolls what it takes to show an element: the boxes that scroll around
    // it, its frame's document down the frame, the page — each the least
    // that brings the element's box in, to the nearest edge.
    void reveal_element(Tab& tab, dom::Element const& element);

    // The focus goes from the page to the toolbar: the page's element lets
    // go of it, and the shell's first (last) stop takes it — the shell's
    // own, or the one an engine's page is a tab of.
    void leave_page(Tab& tab, bool backward);

    // The page takes the focus from the toolbar: its first stop (last,
    // going back); a page with none keeps the focus itself, so its keys
    // scroll it and the next Tab comes back to the toolbar.
    void enter_page_focus(bool backward);

    // The toolbar's stops in the order they stand, those that do something
    // now: back and forward with somewhere to go, reload with a page, the
    // address bar, the star and the reader's button where they apply, the
    // menu.
    std::vector<ChromeStop> chrome_stops();

    void set_chrome_stop(ChromeStop stop);

    void focus_chrome_edge(bool backward);

    // Tab among the toolbar's stops; past either end, into the page.
    void chrome_tab(bool backward);

    // A key while a toolbar button has the keyboard: Tab moves on, the
    // arrows move along the toolbar, Enter and Space press the button,
    // Escape gives the focus back to the page. True when it was taken.
    bool chrome_key(KeyEvent const& key);

    Rect chrome_stop_rect(ChromeLayout const& c, ChromeStop stop) const;

    // A press on the page's content that is no control (HTML §6.6.4 "click
    // focusable", run on mousedown as browsers do): the nearest focusable
    // area around what was pressed takes the focus, not shown; a press on
    // content none holds takes the focus away, and is where Tab goes on
    // from (the sequential focus navigation starting point).
    void press_focus(int x, int y);

    // Enter or Space activating the focused element (Realm::keyboard_click):
    // its click, then what it does. A link is followed as a click on it is,
    // by the shell: where its target says, and with Ctrl or Shift as a click
    // with them — a tab of its own, behind the page with Ctrl, in front with
    // Shift as well (and with Shift alone, which asks for a window: this
    // shell's windows are its tabs).
    void keyboard_activate(Tab& tab, dom::Element const& element, KeyEvent const& key);

    // A key at a focused element that is no form control: Enter on a link,
    // Enter or Space on a summary activate it; on anything else the page has
    // heard the key and the window's own keys (scrolling) go on.
    bool focused_element_key(Tab& tab, KeyEvent const& key);

    // The keys scroll the box the focus is in: a focused scrollable region,
    // or the nearest one around the focused element on the page.
    void scroll_where_focused(Tab& tab);

    // A key while a page control has focus; true when the control took it.
    bool edit_control(KeyEvent const& key);

    // --- Selects (HTML §4.10.7) ----------------------------------------------------

    // Has a select these options selected, and tells the page when that is a
    // change: input, then change. True when it was one.
    bool choose_in_select(Tab& tab, dom::Element const& select, std::vector<dom::Element const*> const& chosen);

    static std::u32string lowered(std::u32string text);

    // What has been typed at a list within the last second, with this
    // letter: the first of the rows after `from` that begins with it — with
    // one letter over and over, each row that does in turn.
    std::optional<std::size_t> find_as_typed(char32_t code_point, std::vector<std::string> const& labels, std::optional<std::size_t> from);

    // A control's box as laid out, and how far the document it is in sits
    // from the page's corner; null for one that is not drawn.
    std::pair<layout::Fragment const*, std::pair<float, float>> control_fragment(Tab& tab, dom::Element const& control) const;

    // The same box in the window.
    std::optional<Rect> control_rect(Tab& tab, dom::Element const& control) const;

    // --- List boxes: a select that shows several rows, or takes several choices

    // The rows of a select, without the options its page's styles hide.
    static std::vector<layout::SelectRow> rows_of(Tab& tab, dom::Element const& select);

    // The option at a height of the window in a list box: the nearest row's
    // that has one.
    dom::Element const* option_at(Tab& tab, dom::Element const& select, int y) const;

    // Scrolls a list box by rows; true when it moved.
    bool scroll_list_box(Tab& tab, dom::Element const& select, int rows);

    // Scrolls a list box as little as shows an option.
    void show_in_list_box(Tab& tab, dom::Element const& select, dom::Element const& option);

    // A list box being pressed: the option the press began at, which the
    // rows up to the pointer are chosen with, and what was chosen before —
    // which Ctrl keeps, and turns over at the rows pressed.
    struct ListDrag {
        dom::Element const* select = nullptr;
        dom::Element const* anchor = nullptr;
        std::vector<dom::Element const*> before; // chosen when the button went down
        std::vector<dom::Element const*> kept; // chosen besides the rows dragged over
        bool choose = true; // or let go, with Ctrl on a chosen row
    };
    std::optional<ListDrag> list_drag;
    // Where the keyboard is in a list box, and where a run of rows chosen
    // with Shift starts.
    dom::Element const* list_cursor = nullptr;
    dom::Element const* list_anchor = nullptr;

    // The options from one to another, either way, in order.
    static std::vector<dom::Element const*> options_between(std::vector<dom::Element const*> const& options, dom::Element const* from, dom::Element const* to);

    // The choice written without telling the page: a drag tells it once, when
    // the button comes up.
    void show_choice(Tab& tab, dom::Element const& select, std::vector<dom::Element const*> const& chosen);

    void press_in_list_box(Tab& tab, dom::Element const& select, int y, platform::Modifiers const& modifiers);

    void drag_in_list_box(Tab& tab, int y);

    void end_list_drag(Tab& tab);

    // The keys of a list box: the arrows, a page and the ends move, Shift
    // with them chooses all the way there, Space (with Ctrl) turns the row
    // over. (Ctrl+A is select_all_in_control.)
    bool list_box_key(Tab& tab, dom::Element const& select, KeyEvent const& key);

    // A press on a control that answers when the button goes down: a
    // drop-down opens, a list box begins choosing. True when it did.
    bool press_in_control(Tab& tab, int x, int y, platform::Modifiers const& modifiers);

    // --- What a reader does to a control's value without typing it --------------------

    // A value the reader chose: the page hears input, and change once it is
    // settled on. True when it was another than the control had.
    bool set_by_reader(Tab& tab, dom::Element const& control, std::string const& value, bool settled);

    void tell_of_value(Tab& tab, dom::Element const& control, bool input, bool change);

    // --- Sliders

    struct SliderDrag {
        dom::Element const* control = nullptr;
        float grabbed = 0; // from the thumb's middle to where it was taken hold of
        std::string before; // the value when the button went down
    };
    std::optional<SliderDrag> slider_drag;

    // Where a point of the window is along a slider and where its thumb's
    // middle is, and the lane between its ends: all in the page's px.
    struct SliderPlace {
        float at = 0;
        float thumb = 0;
        float first = 0; // the thumb's middle with the slider at its low end
        float last = 0;
        bool on_thumb = false;
    };
    std::optional<SliderPlace> slider_place(Tab& tab, dom::Element const& slider, int x, int y) const;

    void move_slider(Tab& tab, dom::Element const& slider, SliderPlace const& place, float middle);

    void press_slider(Tab& tab, dom::Element const& slider, int x, int y);

    void drag_slider(Tab& tab, int x, int y);

    void end_slider_drag(Tab& tab);

    // Whether an element is still in the page or in one of its frames.
    bool holds_control(Tab& tab, dom::Element const* control) const
    {
        return control && tab.document && (holds_anywhere(*tab.document, control) || frames_hold_anywhere(tab.frames, control));
    }

    bool slider_key(Tab& tab, dom::Element const& slider, KeyEvent const& key);

    // --- The small button at a field's end

    struct SpinHold {
        dom::Element const* control = nullptr;
        bool up = true;
        double next = 0; // when it steps again (script_now)
    };
    std::optional<SpinHold> spin_hold;

    // One step of a number field up or down. (With step="any" the reader's
    // steps are of one.)
    bool spin(Tab& tab, dom::Element const& control, bool up);

    // A press on the button at a field's end: a number's arrows, the cross
    // that empties a search. True when it was on one.
    bool press_side_button(Tab& tab, int x, int y);

    bool on_side_button(Tab& tab, dom::Element const& control, int x, int y) const;

    // An arrow held down goes on stepping.
    std::optional<double> next_spin_ms() const
    {
        return spin_hold ? std::optional<double>(std::max(0.0, spin_hold->next - script_now())) : std::nullopt;
    }
    bool advance_spin();

    // --- Dates and times, part by part

    // A date field's parts as the reader leaves them: kept, and the value
    // they make given to the control.
    void set_date_parts(Tab& tab, dom::Element const& control, layout::DateEdit edit);

    bool date_key(Tab& tab, dom::Element const& control, KeyEvent const& key);

    // The value a date field has for this moment.
    std::string date_now(std::string const& type) const;

    // The reader's own time now as a datetime-local's number, on a whole minute.
    double local_now_ms() const;

    // A figure typed in the part of a date that has the keys: the part's
    // next digit, and on to the next part once no other could follow.
    void type_in_date(Tab& tab, dom::Element const& control, char32_t code_point);

    void press_date(Tab& tab, dom::Element const& control, int x, int y);

    // --- What is wrong with a field

    // The field whose problem is being told, of the tab in front. The words
    // are its validation message as it is now, so they follow what is typed
    // and go once it is right; they also go when the focus moves on, at a
    // press, at Escape, and after a time to read them in.
    struct FieldProblem {
        dom::Element const* field = nullptr;
        double until = 0;
    };
    std::optional<FieldProblem> field_problem;

    void tell_problem(Tab& tab, dom::Element const& field);

    void drop_field_problem();

    bool advance_field_problem();

    std::optional<double> next_field_problem_ms()
    {
        return field_problem ? std::optional(std::max(0.0, field_problem->until - script_now())) : std::nullopt;
    }

    // This page's, in this window's own coordinates.
    std::optional<FieldMessage> own_field_message();

    // The one over the page in front, in the window.
    std::optional<FieldMessage> front_field_message();

    // The open picker of a control of this page's, and the one in the page
    // in front, as above.
    std::optional<PickerTold> own_picker()
    {
        return picker_placed() ? std::optional(open_picker->picker->told()) : std::nullopt;
    }
    std::optional<PickerTold> front_picker();

    // An element's box in the window: a control's, or what any other
    // element was laid out as.
    std::optional<Rect> element_rect(Tab& tab, dom::Element const& element) const;

    // --- Pickers

    bool picker_held = false; // the button went down in the open picker

    // What a control has to choose from, opened: by its button, its keys, a
    // script's showPicker(), or a script's click() on one that has nothing else.
    void show_picker(Tab& tab, dom::Element const& control);

    // The open picker, placed by its control as it is now; none (and closed)
    // once the control has gone or the focus has left it.
    bool picker_placed();

    // After a press, a drag or a key in it: the control has the value it is
    // on, and it closes when the reader is done.
    void picker_acted();

    void close_picker();

    // The list of a drop-down select, open under it.
    void open_select_list(Tab& tab, dom::Element const& select);

    // A key while a select's list is open: the arrows go through it without
    // choosing, Enter, Tab and a click choose, Escape leaves it as it was.
    void select_list_key(KeyEvent const& key);

    // The options of a select the keyboard can come to, in order.
    static std::vector<dom::Element const*> open_options(Tab& tab, dom::Element const& select);

    // A key at a select whose list is not open; true when it was the
    // select's. The arrows change the choice at once, Space, Enter, F4 and
    // the arrows with Alt open the list.
    bool select_key(Tab& tab, dom::Element const& select, KeyEvent const& key);

    // A letter typed at a select with its list closed: the next option that
    // begins with what was typed.
    void type_at_select(Tab& tab, dom::Element const& select, char32_t code_point);

    // A typed character into the focused text control, in place of its
    // selection (insertText, with beforeinput and input).
    // Whether a text could be a number once more is typed: a sign, figures
    // with a point among them, and an exponent with a sign and figures.
    static bool begins_a_number(std::u32string_view text);

    void type_into_control(char32_t code_point);

    void mouse_down(int x, int y, int button, platform::Modifiers const& modifiers);

    // A link the reader sends to a tab of its own — Ctrl or the middle button
    // with the click, the link's menu — stays in the tab's container and
    // opens BEHIND the tab in front, which the reader goes on reading —
    // unless their settings have such a tab gone to at once.
    void open_in_new_tab(net::Url const& url, SentBy by = {});

    // A link that asks for a tab of its own (target=_blank) opens in front.
    void open_in_front(net::Url const& url, SentBy by = {});

    // A tab opened from a tab stands beside it. One that comes to the front
    // stands right beside; one opened behind goes after the tabs the tab in
    // front has already opened since it came to the front, so that three
    // links opened from one page stand in the order they were opened. (Where
    // both browsers put them.)
    void open_tab_beside(std::string const& container, net::Url const& url, std::size_t opener, bool to_front,
        std::shared_ptr<bindings::OpenerLink> link = nullptr, std::optional<PostedForm> post = std::nullopt, SentBy by = {});

    // A tab at the strip's end, in front: what the main menu opens.
    void open_tab_in(std::string const& container, net::Url const& url);

    // The reader acted: a page may open a window for the next seconds
    // (HTML §6.4.2's transient activation, at the duration browsers keep).
    static constexpr std::chrono::seconds activation_lasts { 5 };
    void note_activation() { activation_until = std::chrono::steady_clock::now() + activation_lasts; }

    // The keyboard moves whatever the reader last moved by hand, and the
    // page when that box has run out or there is none.
    void scroll_by(int delta);

    // Whether the reader's wheel, keys and bar move a document down its
    // viewport: not when the page said `overflow: hidden` or `clip` of it —
    // on its root or its body — which is how a page holds itself still
    // under a dialog. A script's own scrolling does not ask this.
    static bool reader_scrolls(layout::LayoutResult const& page);

    // Home and End: the far end of whatever the keyboard is moving.
    void scroll_to_end(bool far_end);

    // A wheel over the content: the innermost box under the pointer that
    // can take it, else the page. Whatever took it is what the keyboard
    // moves from here.
    void wheel_at(int x, int y, int notches);

    // The page hears the wheel first, at the element under it, in CSS px; a
    // listener that cancels it keeps the page where it is (UI Events §5.4).
    // `ctrl`: rolled with Ctrl held, which the event says.
    bool wheel_to_page(int x, int y, int dx, int dy, bool ctrl = false);

    // The wheel rolled over the page with Ctrl held: the page hears it as
    // such — a map, a drawing board zooms itself and cancels it — and what
    // it lets pass zooms the page a step, away from the reader in.
    void zoom_wheel_at(int x, int y, int notches);

    // The same from a touchpad, whose travel comes in device px: a step
    // for every two of the wheel's own.
    void zoom_scroll_at(int x, int y, int dy);

    // Where the window must not scroll the page ahead of its thread: over a
    // wheel listener that may cancel the wheel, or a box inside the page
    // that would take the wheel itself. Page px, as the boxes lie.
    void wheel_regions(Tab const& tab, std::vector<Rect>& out, bool& everywhere) const;

    // The content under the point moves by `delta` device px, positive
    // bringing what is below into view: the scrolling box under the point
    // takes what it can, else the page.
    float list_travel = 0; // of the wheel over a list box, less than a row yet
    void scroll_pixels_at(int x, int y, int delta);

    void key_down(KeyEvent const& key);

    void edit_address(KeyEvent const& key);

    // --- An input method's composing text -------------------------------------

    // Shown at the focused field's caret, underlined, and part of nothing
    // until the method commits it as text; empty clears it.
    void commit_text(std::string const& text);

    void set_preedit(std::string const& text);

    // Text or a key arrived, or focus moved: whatever was composing is over
    // (a method commits what it composed before anything else is typed).
    void clear_preedit();

    // The band along the window's edges that resizes it, when the shell
    // draws the frame: which edge or corner a point is in, or none.
    Browser::WindowRequest resize_edge_at(int x, int y) const;

    // Composing text belongs to the field that had focus when it was set:
    // once focus has moved on, it is over.
    void drop_stale_preedit();

    // The caret's box of the focused field, window coordinates: where an
    // input method composes.
    std::optional<Rect> text_input_area();

    void text_input(char32_t code_point);

    // --- Painting ------------------------------------------------------------------

    // A button's icon is drawn four sevenths the button's size: sixteen px in
    // a button of twenty-eight, and in step with it at any scale.
    int icon_size() const { return std::max(8, theme.button_size * 4 / 7); }

    // The extensions' buttons: each its extension's own picture — the
    // first letter of its name where it has none this draws — and over its
    // foot the few characters its script badged it with for this tab.
    void paint_extension_buttons(ChromeLayout const& c);

    void paint_button(Rect const& rect, Icon icon, bool enabled, bool hovered, bool held = false);

    // Only video pictures changed since the frame was painted: each is
    // painted again where that paint put it — the page's own layers over it
    // included, painted from the same layout at the same place — and the
    // rest of the window is left as it is. A frame of video costs the
    // player's rectangle, not the window.
    void paint_videos();

    void paint();

    // The tab strip, the toolbar with the bookmarks bar, and the find bar.
    void paint_header(ChromeLayout const& c, Tab const* const tab, net::Url const* const url);

    // The page, and what lies over it: the developer tools, the palette,
    // the words at the page's foot, the menus.
    // The page into `content` (the view, scrolled to tab.scroll_y, no
    // fixed boxes), through the bands kept around it. A band whose
    // signature (paint::band_signatures) and epoch (tall_epoch) are what
    // they were when it was painted is shown as it is; only the view's
    // bands that are not, or are tall_band_trust_ms old (anything that
    // changed what is shown without saying so shows by then), are painted
    // again. The bands off the view are then brought up to date a few at a
    // time, nearest the view first, within a few milliseconds; tall_pending
    // asks for the next turn while any is behind. A page with videos has
    // its view painted whole each time, as its videos' places are noted by
    // the painting.
    // What every kept band was painted under: a change the bands' own
    // signatures cannot see moves it — any `dirty.mark()` but those that
    // only restyle and lay out (dirty.covered()), a whole restyle, and the
    // stylesheets' pictures changing (but for the frames of one that moves).
    std::uint64_t tall_epoch(Tab const& tab) const;

    // The sticky boxes painted apart, for the layout the tab has now.
    void refresh_sticky_apart(Tab const& tab);

    // --- Boxes shown apart as planes ------------------------------------
    //
    // A box whose transform or opacity an animation runs is not painted
    // into the page's bands. It is painted once, alone, as a plane, and
    // handed to the window with where it will be over the next seconds:
    // the window's compositor moves it frame by frame, however long the
    // page's thread is kept, and the page paints nothing while it moves.
    // (SASHFOLD_PLANES=0: every box is painted into the bands, as before.)
    static bool planes_wanted();
    static std::uint64_t fold(std::uint64_t seed, std::uint64_t value);
    static std::uint64_t fold(std::uint64_t seed, double value);
    static std::uint64_t fold(std::uint64_t seed, void const* value)
    {
        return fold(seed, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(value)));
    }
    static std::uint64_t fold(std::uint64_t seed, Rect const& value);

    // Where the box will be: its animations read at the frames to come
    // (css::animated_styles_at), each as where a point measured from the
    // box's corner lands on the page. One round of a single animation that
    // never ends, when it is short; else the next four seconds, said again
    // before they run out. False when the box cannot be followed (it would
    // pass behind the viewer).
    bool sample_plane(Tab const& tab, css::DocumentAnimations const& animations, dom::Element const& element, layout::Fragment const& box,
        std::vector<css::Animation const*> const& list, double corner_x, double corner_y, Rect const& ink, KeptPlane& kept) const;

    struct ActivePlane {
        KeptPlane* kept = nullptr;
        layout::Fragment const* box = nullptr;
    };

    // The boxes shown apart at this painting, in the order they paint: those
    // an animation moves in nothing but transform and opacity, that can be
    // painted as planes, and that nothing painted after them paints over
    // (the painter is asked, by painting where each goes with and without
    // what comes after it: paint::ApartBoxes).
    std::vector<ActivePlane> refresh_planes(Tab const& tab);

    // --- Boxes whose scrolling the window does ---------------------------
    //
    // What is inside a box that scrolls is not painted into the page's
    // bands either. It is painted in bands of its own, as the page is, and
    // handed to the window with the box's scrollport: a wheel over the box
    // moves its contents in the window at once, and the page hears of it
    // when its thread gets there. The box's own background, borders and
    // bars stay in the page's bands.
    struct ActiveScroller {
        KeptScroller* kept = nullptr;
        layout::Fragment const* box = nullptr;
        Rect port;
        int origin_x = 0; // where its contents begin on the page, scrolled as they are now
        int origin_y = 0;
        int offset_x = 0;
        int offset_y = 0;
        int max_x = 0;
        bool holds_push = false; // ShownScroller::holds_push
        int max_y = 0;
        int rows = 0; // of its contents
        int columns = 0;
    };

    // The boxes whose contents are shown apart at this painting: those that
    // scroll down the page alone, whose contents move as one with them
    // (paint::can_scroll_apart), and for which the page's bands with the
    // contents laid over them are the picture the page paints — asked by
    // painting the scrollport both ways (a level or two apart at the rims
    // of letters is how the two round, and is let pass).
    std::vector<ActiveScroller> refresh_scrollers(Tab const& tab, std::vector<ActivePlane> const& planes, double now_ms);

    // `on_gpu`: the bands are drawn there, and nothing is put into `content`
    // (which is empty): the page is said in parts.
    void paint_banded(Tab const& tab, Bitmap& content, int band_width, int view_height, int reach, double now_ms,
        std::vector<ActivePlane> const& planes, std::vector<ActiveScroller> const& scrollers, gpu::raster::PagePainter* on_gpu, bool together);

    // The page in front as layers, where paint_below would have drawn it
    // into the frame: the same pictures in the same order.
    void add_page_layers(ChromeLayout const& c, Tab const* const tab);

    // A picture put in its place by a placement, as layers: what is under
    // it, then the picture where the placement says. (`x`, `y`: where the
    // place's corner is in the window; `place` what of it can be seen.)
    void add_placed_layers(PicturePatch const& patch, int x, int y, Rect place);

    // The frame, already painted, as a plan.
    void make_plan();

    void paint_below(ChromeLayout const& c, Tab const* const tab, std::optional<FieldMessage> const& field_message);

    // The open menus, over everything else: a bordered box each, a row an
    // item — its check mark, its label, and at the right end its shortcut
    // or the mark of a submenu — the highlighted row lit, an item that
    // cannot be chosen dimmed, a separator a line.
    void paint_menus(ChromeLayout const& c);

    bool can_go(int delta) const;

    // Whether what the shell has to say is worth a box over the page: where
    // a link leads, what is loading, a notice — not that a load is done,
    // which is what a page being there already says.
    static bool status_worth_showing(std::string const& said) { return !said.empty() && !said.starts_with("Done"); }

    std::string status_text() const;

    // The page as text: runs on one line concatenate (words and the spaces
    // between them are separate runs), a new baseline starts a new line.
    static void collect_text(layout::Fragment const& fragment, std::string& out,
        float& last_baseline);
};

}
