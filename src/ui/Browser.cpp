#include "ui/Browser.h"
#include "ui/ChromeText.h"
#include "ui/BuiltinChooser.h"
#include "ui/FieldEdit.h"
#include "ui/SpellService.h"
#include "ui/Forms.h"
#include "ui/Frames.h"

#include "html/PreloadScanner.h"
#include "html/Serializer.h"

#include "bindings/LayoutOracle.h"
#include "bindings/Realm.h"
#include "bindings/Workers.h"
#include "core/AnimatedImage.h"
#include "core/TraceClock.h"
#include "core/Ascii.h"
#include "core/Json.h"
#include "core/Unicode.h"
#include "css/Animation.h"
#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "dom/Focus.h"
#include "html/DocumentBase.h"
#include "html/TreeBuilder.h"
#include "js/Interpreter.h"
#include "js/ScriptPreparer.h"
#include "layout/Layout.h"
#include "layout/RunGlyphs.h"
#include "media/FrameDecoder.h"
#include "net/Http.h"
#include "paint/Painter.h"
#include "platform/CaretBlink.h"
#include "platform/Clipboard.h"
#include "platform/MemoryWatch.h"
#include "platform/Random.h"
#include "platform/Tls.h"
#include "platform/ScriptThread.h"
#include "storage/IndexedDb.h"
#include "text/Face.h"
#include "text/FontManager.h"
#include "text/SashfoldMono.h"
#include "ui/PageCompositor.h"
#include "ui/PageImages.h"
#include "ui/PdfViewer.h"
#include "ui/Cosmetic.h"
#include "ui/BookmarkSources.h"
#include "ui/Bookmarks.h"
#include "ui/BookmarksPage.h"
#include "ui/Downloads.h"
#include "ui/Icons.h"
#include "ui/InternalPages.h"
#include "ui/KeySettings.h"
#include "ui/KeySheet.h"
#include "ui/PageAccessibility.h"
#include "ui/Reader.h"
#include "ui/SecurityKeys.h"
#include "ui/SourceSet.h"
#include "ui/ThemeGallery.h"
#include "ui/ThemeImport.h"
#include "ui/UpdateCheck.h"

#include <iostream>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <future>
#include <cmath>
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
#include <set>
#include <memory>
#include <thread>
#include <unordered_set>
#include <utility>

namespace sashfold::ui {

using platform::Cursor;
using platform::Key;
using platform::KeyEvent;

namespace {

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
std::vector<std::string>& chrome_font_families()
{
    static std::vector<std::string> families;
    return families;
}

// (A page's engine draws its own menus and the words at its foot in the
// chrome's face, on a thread of its own: the list is read and set under this.)
std::mutex& chrome_font_mutex()
{
    static std::mutex mutex;
    return mutex;
}

// A list of families as CSS writes one: split at its commas, the space and
// the quotes about each taken off.
void set_chrome_font_family(std::string_view list)
{
    std::lock_guard<std::mutex> const lock(chrome_font_mutex());
    std::vector<std::string>& families = chrome_font_families();
    families.clear();
    std::size_t at = 0;
    while (at <= list.size()) {
        std::size_t const comma = std::min(list.find(',', at), list.size());
        std::string_view name = list.substr(at, comma - at);
        while (!name.empty() && (name.front() == ' ' || name.front() == '"' || name.front() == '\''))
            name.remove_prefix(1);
        while (!name.empty() && (name.back() == ' ' || name.back() == '"' || name.back() == '\''))
            name.remove_suffix(1);
        if (!name.empty())
            families.emplace_back(name);
        at = comma + 1;
    }
}

text::FontStack const& chrome_fonts(bool bold = false)
{
    text::FontRequest request;
    {
        std::lock_guard<std::mutex> const lock(chrome_font_mutex());
        request.families = chrome_font_families();
    }
    if (request.families.empty())
        request.families = { "system-ui", "sans-serif" };
    request.weight = bold ? 700 : 400;
    request.page_fonts = false;
    return text::FontManager::instance().resolve(request);
}

float text_width(std::u32string_view text, float size)
{
    return chrome_fonts().measure(text, size);
}

// The advance of the first `count` code points of a string of the chrome's:
// where a caret stands, where an underline begins.
float text_width_to(std::u32string_view text, std::size_t count, float size)
{
    return text_width(text.substr(0, std::min(count, text.size())), size);
}

// The ascent and descent of a page run's face at its size.
text::FaceMetrics run_metrics(layout::TextRun const& run)
{
    float const size = run.style->font_size;
    if (run.fonts)
        return run.fonts->primary().metrics(size);
    return text::FaceMetrics { size * font_ascent_ratio, size * font_descent_ratio, 0 };
}

// The advance of the first `count` code points of a page run.
float prefix_width(layout::TextRun const& run, std::size_t count)
{
    std::u32string_view const text(run.text);
    std::u32string_view const prefix = text.substr(0, std::min(count, text.size()));
    float const size = run.style->font_size;
    // A run set in more than the built-in face: where its character `count`
    // begins as shaped and drawn (a cluster's room shared out among its
    // characters), the spacing in it.
    if (run.fonts && (run.shaped || !run.fonts->builtin_alone()))
        return layout::run_character_stops(run)[prefix.size()];
    // A run with no faces of its own is the built-in face's, not the chrome's.
    float width = run.fonts ? run.fonts->measure(prefix, size) : text::SashfoldMono::measure(prefix, size);
    // And the spacing the layout and the painter step after each letter and
    // word separator: a find band or a selection covers the drawn letters.
    css::ComputedStyle const& style = *run.style;
    if (style.letter_spacing != 0 || style.word_spacing != 0) {
        width += style.letter_spacing * static_cast<float>(prefix.size());
        if (style.word_spacing != 0)
            width += style.word_spacing * static_cast<float>(std::count(prefix.begin(), prefix.end(), U' '));
    }
    return width;
}

// A string of the chrome's, shaped as text_width measures it (a paragraph
// of its own, text/ShapedText.h): each glyph in the face that has it, at
// its pen and offset, a weight the face was not made in drawn heavier.
void draw_text(Bitmap& target, std::u32string_view text, float x, float baseline, float size,
    Color color, bool bold = false)
{
    text::FontStack const& fonts = chrome_fonts(bold);
    text::TextShaping shaping;
    shaping.size = size;
    shaping.paragraph = true;
    std::shared_ptr<text::ShapedText const> const shaped = fonts.shape(text, shaping);
    for (text::PlacedGlyph const& glyph : shaped->glyphs) {
        glyph.face->draw_glyph(target, glyph.glyph, x + glyph.x_offset, baseline + glyph.y_offset, size, color,
            bold && !glyph.face->is_bold(), false);
        x += glyph.advance;
        x += glyph.word_space;
    }
}

// The baseline that centers the chrome's face — its ascent and its descent
// at the size — in a rect.
float centered_baseline(Rect const& rect, float size)
{
    text::FaceMetrics const metrics = chrome_fonts().primary().metrics(size);
    return static_cast<float>(rect.y)
        + (static_cast<float>(rect.height) - metrics.ascent - metrics.descent) / 2.0f + metrics.ascent;
}

// The string, or as much of its beginning as fits the width with an
// ellipsis after it: by what the words measure, not by their count.
std::u32string ellipsize(std::u32string text, float max_width, float size)
{
    if (max_width <= 0)
        return {};
    if (text_width(text, size) <= max_width)
        return text;
    float const room = max_width - text_width(std::u32string_view(&glyph_ellipsis, 1), size);
    if (room < 0)
        return {};
    // The longest beginning that leaves the ellipsis its room.
    std::size_t low = 0;
    std::size_t high = text.size();
    while (low < high) {
        std::size_t const middle = (low + high + 1) / 2;
        if (text_width_to(text, middle, size) <= room)
            low = middle;
        else
            high = middle - 1;
    }
    text.resize(low);
    text.push_back(glyph_ellipsis);
    return text;
}

std::string collapse_whitespace(std::string_view text)
{
    std::string out;
    bool pending_space = false;
    for (char const c : text) {
        bool const space = c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
        if (space) {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space) {
            out += ' ';
            pending_space = false;
        }
        out += c;
    }
    return out;
}

std::string find_title(dom::Node const& node)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_html("title")) {
            std::string text;
            for (dom::Node const* child : element.children()) {
                if (child->is_text())
                    text += static_cast<dom::Text const*>(child)->data;
            }
            return collapse_whitespace(text);
        }
    }
    for (dom::Node const* child : node.children()) {
        std::string const title = find_title(*child);
        if (!title.empty())
            return title;
    }
    return {};
}

// The href of the page's icon: the last <link> whose rel tokens include
// "icon" and that has an href (§4.6.6.1 makes the last of the equally
// appropriate ones the one to use); empty when the page names none.
std::string find_icon_href(dom::Node const& node)
{
    std::string found;
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_html("link")) {
            dom::Attr const* const rel = element.find_attribute("rel");
            dom::Attr const* const href = element.find_attribute("href");
            if (rel != nullptr && href != nullptr && !href->value.empty()) {
                std::string token;
                bool is_icon = false;
                for (char const c : rel->value + " ") {
                    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
                        if (ascii_ci_equals(token, "icon"))
                            is_icon = true;
                        token.clear();
                    } else {
                        token += c;
                    }
                }
                if (is_icon)
                    return href->value;
            }
        }
    }
    for (dom::Node const* child : node.children()) {
        std::string const href = find_icon_href(*child);
        if (!href.empty())
            found = href;
    }
    return found;
}

dom::Element const* find_anchor_target(dom::Node const& node, std::string_view id)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (dom::Attr const* const attribute = element.find_attribute("id");
            attribute && attribute->value == id)
            return &element;
        if (element.is_html("a")) {
            if (dom::Attr const* const name = element.find_attribute("name");
                name && name->value == id)
                return &element;
        }
    }
    for (dom::Node const* child : node.children()) {
        if (dom::Element const* const found = find_anchor_target(*child, id))
            return found;
    }
    return nullptr;
}

bool starts_with_ci(std::string_view text, std::string_view prefix)
{
    return text.size() >= prefix.size() && ascii_ci_equals(text.substr(0, prefix.size()), prefix);
}

bool is_web_scheme(std::string const& scheme)
{
    return scheme == "http" || scheme == "https";
}

bool is_navigable_scheme(std::string const& scheme)
{
    return is_web_scheme(scheme) || scheme == "file" || scheme == "data" || scheme == "about"
        || scheme == "view-source" || scheme == "reader";
}

// strict-origin-when-cross-origin, the default: the full URL to the same
// origin, the origin alone across origins, nothing on an https-to-http
// downgrade, and nothing from pages that are not web origins.
std::string referrer_for(net::Url const* from, net::Url const& to)
{
    return default_referrer(from, to);
}

std::size_t previous_code_point(std::string const& text, std::size_t at)
{
    if (at == 0)
        return 0;
    --at;
    while (at > 0 && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80)
        --at;
    return at;
}

std::size_t next_code_point(std::string const& text, std::size_t at)
{
    if (at >= text.size())
        return text.size();
    ++at;
    while (at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80)
        ++at;
    return at;
}

bool same_url(std::optional<net::Url> const& a, std::optional<net::Url> const& b)
{
    if (!a || !b)
        return !a && !b;
    return a->serialize() == b->serialize();
}

std::string host_of(net::Url const& url)
{
    return url.has_host() && !url.host.empty() ? url.serialize_host() : url.serialize();
}

bool is_about_blank(net::Url const& url)
{
    return url.scheme == "about" && url.serialize_path() == "blank";
}

bool is_about_newtab(net::Url const& url)
{
    return url.scheme == "about" && url.serialize_path() == "newtab";
}

Color mix(Color a, Color b, float amount)
{
    auto const channel = [amount](std::uint8_t x, std::uint8_t y) {
        return static_cast<std::uint8_t>(std::lround(x + (static_cast<float>(y) - x) * amount));
    };
    return Color::rgb(channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b));
}

WallTime local_now()
{
    std::time_t const now = std::time(nullptr);
    std::tm local {};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    return WallTime { local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_wday, local.tm_hour,
        local.tm_min, local.tm_sec };
}

std::string trim(std::string const& text)
{
    std::size_t start = 0;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t'))
        ++start;
    std::size_t end = text.size();
    while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t'))
        --end;
    return text.substr(start, end - start);
}

std::string_view bytes_view(std::vector<std::uint8_t> const& bytes)
{
    return std::string_view(reinterpret_cast<char const*>(bytes.data()), bytes.size());
}

} // namespace

float chrome_text_width(std::u32string_view text, float size) { return text_width(text, size); }
void chrome_draw_text(Bitmap& target, std::u32string_view text, float x, float baseline, float size, Color color, bool bold)
{
    draw_text(target, text, x, baseline, size, color, bold);
}
float chrome_centered_baseline(Rect const& rect, float size) { return centered_baseline(rect, size); }
std::u32string chrome_ellipsize(std::u32string text, float max_width, float size) { return ellipsize(std::move(text), max_width, size); }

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
        std::optional<HistoryEntry> entry;
        bool fell_back = false;
        std::vector<std::shared_ptr<net::FetchTicket>> blocking;
        std::chrono::steady_clock::time_point waiting_since;
        // The document's body as it arrives, and the scan of it that may be
        // under way (scan_arriving): how much had come when the last began.
        std::shared_ptr<net::BodyTap> tap;
        std::future<std::optional<ArrivingScan>> scanning;
        std::size_t scanned_bytes = 0;
    };

    // Where a picture's bytes came from: the URL its redirects ended at and
    // what its response said of reading it from another origin.
    struct PictureOrigin {
        net::Url from;
        std::string allow_origin;
        bool allow_credentials = false;
    };
    using PictureOrigins = std::unordered_map<std::string, PictureOrigin>;

    static void note_picture_origin(PictureOrigins& origins, net::Url const& requested, net::FetchResponse const& response)
    {
        PictureOrigin origin;
        origin.from = response.final_url;
        if (std::string const* const allow = net::find_header(response.headers, "access-control-allow-origin"))
            origin.allow_origin = *allow;
        if (std::string const* const credentials = net::find_header(response.headers, "access-control-allow-credentials"))
            origin.allow_credentials = *credentials == "true";
        origins[requested.serialize(true)] = std::move(origin);
    }

    struct Engine;

    struct Tab {
        std::vector<HistoryEntry> history;
        std::size_t index = 0;
        // The tab's sessionStorage, an area per origin, which its pages keep
        // through navigations and reloads (HTML §12.2.2) and which goes with it.
        std::shared_ptr<std::map<std::string, bindings::StorageArea>> session_storage
            = std::make_shared<std::map<std::string, bindings::StorageArea>>();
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
        // The site whose page here has asked to show notifications, while
        // the reader has not answered: the question's bar is this tab's.
        std::string permission_ask;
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
        Profile page_profile;
        Browser::EngineAccount page_account;
        bool page_loading = false;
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
        // The realm's mutation count the styles and layout below reflect;
        // when the realm has moved on, they are computed again before use.
        std::uint64_t page_mutations = 0;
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
        std::unordered_map<Bitmap const*, std::shared_ptr<media::VideoPipeline>> video_pipelines;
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
        std::vector<layout::TextRun const*> runs; // the layout's runs in tree order
        std::optional<Selection> selection; // positions into `runs`; dropped with the layout
        // The document's selection version this tab's selection was last
        // made from or given to (Realm::selection_version), so that a
        // script's change to it is drawn.
        std::uint64_t selection_seen = 0;
        std::vector<Match> matches; // the find bar's query in this tab, refreshed with the layout
        std::size_t current_match = 0;
        dom::Node const* inspected = nullptr; // devtools: the node under inspection
        int tree_scroll = 0; // devtools: the first tree line shown
        bool images_owed = false; // pictures left for a later pass, taken on the next tick
        std::optional<Navigating> navigating; // a load on its way, the tab showing what it showed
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
    };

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
    using ShellRequest = std::function<void(Impl& shell, std::size_t tab)>;

    // What an engine says of its page, for the shell's mirror of the tab.
    struct Said {
        std::vector<HistoryEntry> history; // as the page's, without the pages' bytes
        std::size_t index = 0;
        std::string status;
        std::shared_ptr<Bitmap const> favicon;
        std::string favicon_key;
        bool navigating = false; // a load on its way that has not reached the tab
        bool fullscreen = false; // an element of the page is shown full screen
        bool modal = false; // a menu of the page's is open, or its link hints: the keys are its
        bool menu_open = false;
        std::string find_status; // "3 of 12", for the bar the shell draws
        Browser::WindowRequest window_request = Browser::WindowRequest::None;
        std::optional<Bookmarks> bookmarks; // the reader's, when the page about them changed them
        std::vector<ShellRequest> requests;
        // What the window's loop reads of the page in front every turn, said
        // by a page that has a thread of its own once it has laid itself
        // out: the pointer's shape over it, the caret of its focused field
        // (in the page's own frame), what it has counted, whether it is
        // loading.
        platform::Cursor cursor = platform::Cursor::Arrow;
        std::optional<Rect> text_input_area;
        Profile profile;
        Browser::EngineAccount account;
        bool loading = false;
    };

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

    // Where a box that an animation moves is, over time: at `first_ms` on
    // the host's clock and every `step_ms` after, where a point measured
    // from the box's own corner lands on the page (three rows of three),
    // and how much of the box shows. `repeats`: the samples are one round
    // of an animation that never ends, played again and again. A time
    // between two samples is read between them; past the last, the last
    // holds until the page says more.
    struct PlaneMotion {
        double first_ms = 0;
        double step_ms = 0;
        bool repeats = false;
        std::vector<std::array<double, 9>> to_page;
        std::vector<float> opacity;
    };
    static bool plane_at(PlaneMotion const& motion, double now_ms, std::array<double, 9>& to_page, float& opacity)
    {
        std::size_t const count = motion.to_page.size();
        if (count == 0 || count != motion.opacity.size() || !(motion.step_ms > 0))
            return false;
        double at = (now_ms - motion.first_ms) / motion.step_ms;
        if (!std::isfinite(at))
            return false;
        auto const whole = static_cast<double>(count);
        if (motion.repeats) {
            at = std::fmod(at, whole);
            if (at < 0)
                at += whole;
        } else {
            at = std::clamp(at, 0.0, whole - 1);
        }
        std::size_t const first = std::min(count - 1, static_cast<std::size_t>(std::floor(at)));
        std::size_t const second = motion.repeats ? (first + 1) % count : std::min(count - 1, first + 1);
        double const weight = std::clamp(at - std::floor(at), 0.0, 1.0);
        for (std::size_t i = 0; i < 9; ++i)
            to_page[i] = motion.to_page[first][i] + (motion.to_page[second][i] - motion.to_page[first][i]) * weight;
        opacity = motion.opacity[first] + (motion.opacity[second] - motion.opacity[first]) * static_cast<float>(weight);
        return true;
    }
    // Two of those in a row: `inner` first.
    static std::array<double, 9> planes_joined(std::array<double, 9> const& outer, std::array<double, 9> const& inner)
    {
        std::array<double, 9> out {};
        for (std::size_t row = 0; row < 3; ++row)
            for (std::size_t column = 0; column < 3; ++column)
                out[row * 3 + column] = outer[row * 3] * inner[column] + outer[row * 3 + 1] * inner[3 + column] + outer[row * 3 + 2] * inner[6 + column];
        return out;
    }
    static std::array<double, 9> plane_moved(double x, double y) { return { 1, 0, x, 0, 1, y, 0, 0, 1 }; }
    // A box shown apart from the page's bands, as the page says it: its
    // picture, where the picture's corner lies from the box's own, where
    // the box is over time, and what clips it (page px; none: nothing).
    struct ShownPlane {
        std::shared_ptr<Bitmap const> picture;
        double offset_x = 0;
        double offset_y = 0;
        std::shared_ptr<PlaneMotion const> motion;
        std::optional<Rect> clip;
    };

    // What the window scrolls on its own while the page's thread is busy
    // (async scrolling, as every engine does it): the page painted taller
    // than its part of the window, without its fixed boxes, and those boxes
    // on a layer of their own that stays where it is. `origin_y` is the
    // page's y at the tall picture's top row, `scroll_y` where the page
    // stood when it was painted, `wheels_applied` how many of the window's
    // wheel steps it had taken by then. Device px throughout.
    struct ScrollPicture {
        // The page around the view without its fixed boxes, in bands of
        // tall_band_rows rows, each by the page row it starts at: a band is
        // never changed once said, so the window may draw it while the
        // page paints the next one.
        std::vector<std::pair<int, std::shared_ptr<Bitmap const>>> bands;
        std::shared_ptr<Bitmap const> fixed;
        // Where the shell draws the page's pictures as layers (in_layers):
        // what was painted over the page at `scroll_y` and moves with it —
        // the selection, the carets, the find bar's matches — or none; and
        // the scroll bar's thumb, which is then not in `fixed`, with its
        // place in the view.
        std::shared_ptr<Bitmap const> over;
        Rect over_rect; // the part of the view `over` is a picture of
        std::shared_ptr<Bitmap const> thumb;
        Rect thumb_rect;
        // The boxes an animation moves, left out of the bands and shown
        // over them in this order, each where its motion has it at the
        // time: the window goes on moving them while the page is busy.
        // `frame_ms` is the host's time of the page's frame this was
        // painted at.
        std::vector<ShownPlane> planes;
        double frame_ms = 0;
        // Painted so: the bands, the planes, `over`, `fixed` and `thumb`
        // together are all of the page's picture.
        bool in_parts = false;
        int origin_y = 0;
        int scroll_y = 0;
        int max_scroll = 0;
        std::uint64_t wheels_applied = 0;
        // Where a wheel is the page's to decide (wheel_regions), page px;
        // or everywhere.
        std::vector<Rect> wheel_regions;
        bool wheel_everywhere = false;
    };

    struct Engine {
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
        std::shared_ptr<Bitmap const> picture;
        std::shared_ptr<PicturePatches const> patches;
        std::shared_ptr<ScrollPicture const> scroll_picture; // said with `picture`
        std::uint64_t pictures = 0;
        std::uint64_t whole_pictures = 0;
        // What the shell that keeps the chrome has taken of those, and what
        // it last told the page: its size and scale, the bookmarks as they
        // stood, the theme by its count.
        std::uint64_t pictures_taken = 0;
        std::uint64_t whole_pictures_taken = 0;
        std::uint64_t bookmarks_told = ~std::uint64_t { 0 };
        // What the page has asked of the shell, not yet done.
        std::vector<ShellRequest> requests;
        // The engine drew the blank page its tab began as, when it was made:
        // the shell's first drawing of that tab is already done.
        bool began_blank = false;
        // Whether the page was last told it is the one shown.
        bool shown_told = false;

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
        bool finished = false;
        Rect told_rect;
        float told_scale = 1;
        std::optional<Bookmarks> told_bookmarks;
        bool said_new = false;
        Said said;
        std::shared_ptr<KeptHistory> leave_history; // where its history goes as it ends
        // The page went full screen (true) or left it (false), said by its
        // thread the moment it did, ahead of the end of its turn.
        std::optional<bool> fullscreen_now;
        std::function<void()> wake_shell;
        std::optional<platform::ScriptThread> thread;
        // Held by the page's thread through each turn of its loop, and by
        // whoever reads the page in place between turns (FrontPage).
        std::mutex turn;
    };

    // What an engine with a thread of its own is made from, on that thread.
    struct EngineSetup {
        Loader* loader = nullptr;
        Theme theme;
        Rect rect;
        float scale = 1;
        Tab tab;
        bool blank = false;
        bool shown = false;
        std::string downloads_directory;
        std::string user_themes_directory;
        std::string theme_gallery_api;
        std::size_t js_heap_limit = 0;
        std::string newer_version;
        bool update_checks = false;
        bool update_waits = false;
        bool update_installs = false;
        std::map<std::string, bool> notification_sites;
        bool notifications_available = false;
        bindings::WorkerThreads* worker_threads = nullptr;
        bool video_layers = true;
        bool in_layers = false;
        std::function<std::shared_ptr<media::VideoPipeline>(std::string const& codec_id, std::span<std::uint8_t const> codec_private, std::string& error)> video_opener;
        std::vector<Browser::Container> containers;
        std::vector<Browser::ThemePreset> theme_presets;
        std::string bookmark_backups_directory;
        std::string bookmark_sources_home;
        std::function<double()> clock;
        std::function<WallTime()> wall_clock;
        bool window_active = true;
        bool window_visible = true;
        bool caret_blinks = false;
        std::optional<platform::CaretBlink> caret_blink_fixed;
        std::shared_ptr<SpellService> spell;
        bool devtools_open = false;
        bool find_open = false;
        std::string find_query;
        Bookmarks bookmarks;
    };

    // The pages' engines each have a thread of their own: this shell's
    // caller — the window's thread — hands them jobs and never waits.
    bool page_threads = false;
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
        std::shared_ptr<Bitmap const> bitmap;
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
    };
    std::vector<KeptPlane> kept_planes;
    std::uint64_t planes_fold = 0; // which boxes are apart, folded into tall_epoch
    double planes_frame_ms = 0; // the host's time of the page's frame, for its planes
    std::vector<ShownPlane> painted_planes; // as the last painting had them, for its ScrollPicture
    // The window: the time it last showed the planes of the page in front at.
    std::optional<double> planes_shown_at;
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
    std::shared_ptr<Bitmap const> shown_picture;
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
        Reader,
        Star, // bookmark this page
        NewTab,
        Tab,
        TabClose,
        Address,
        FindBox,
        PermissionAllow, // the buttons of a page's question
        PermissionBlock,
        PermissionClose,
        PermissionBar, // the bar itself, off its buttons
        DevtoolsTree,
        DevtoolsStyles,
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
        Bookmark, // one on the bar: hover_index says which of those shown
        BookmarksOverflow, // the chevrons at the bar's right end
        BookmarksBar, // the bar, off its bookmarks
    };

    Loader& loader;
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
    std::shared_ptr<SpellService> spell;
    std::uint64_t spell_seen = 0; // the dictionary (SpellService::version) the texts were last checked with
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
    std::string downloads_directory;
    // The reader's own themes (the profile's themes folder): where a theme
    // of another browser's, downloaded, is converted into. Empty: none is.
    std::string user_themes_directory;
    // Where about:themes reads Firefox's themes from: the add-ons site's
    // public search endpoint (a script's harness names a file instead).
    std::string theme_gallery_api = "https://addons.mozilla.org/api/v5/addons/search/";
    // Set by a download that turned out to be a theme and was put on: the
    // page the reader was on stays, and nothing was saved.
    bool theme_adopted = false;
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
        std::size_t tab = 0;
        dom::Element const* control = nullptr;
        std::unique_ptr<platform::FileChooser> chooser;
        platform::FileChoice choice;
    };
    std::optional<OpenChooser> open_chooser;
    // The chooser the window draws itself, where the desktop has none (it is
    // open_chooser's, while it is open); and the folder it was last left in,
    // where the next one opens.
    BuiltinChooser* builtin_chooser = nullptr;
    std::string builtin_chooser_folder;
    std::unique_ptr<BuiltinChooser> make_builtin_chooser(platform::FileChoice choice)
    {
        {
            std::lock_guard const lock(wake_sink->mutex);
            wake_sink->wake = wake_window;
        }
        std::string start = builtin_chooser_folder;
        auto made = std::make_unique<BuiltinChooser>(std::move(choice), std::move(start), [sink = wake_sink] {
            std::lock_guard const lock(sink->mutex);
            if (sink->wake)
                sink->wake();
        });
        builtin_chooser = made.get();
        dirty.mark();
        return made;
    }
    ChooserLook chooser_look() const
    {
        Theme const& t = theme;
        ChooserLook look;
        look.background = t.popup_background;
        look.border = t.popup_border;
        look.text = t.popup_text;
        look.muted = t.popup_text_muted;
        look.disabled = t.popup_disabled_text;
        look.highlight = t.popup_highlight;
        look.highlight_text = t.popup_highlight_text;
        look.accent = t.accent;
        look.field_background = t.address_background;
        look.font_size = t.font_size / std::max(0.5f, scale);
        look.scale = scale;
        return look;
    }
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
    bool front_key_sheet()
    {
        Tab const* const front = engine_self ? nullptr : active_tab();
        std::optional<KeySheetState> const state = front ? security_keys->state_for(key_owner(*front)) : std::nullopt;
        if (!state)
            return false;
        key_sheet.update(*state);
        key_sheet.layout(layout_chrome().content, layout_chrome().address.x, key_sheet_look());
        return true;
    }
    KeySheetLook key_sheet_look() const
    {
        ChooserLook const popup = chooser_look();
        KeySheetLook look;
        look.background = popup.background;
        look.border = popup.border;
        look.text = popup.text;
        look.muted = popup.muted;
        look.highlight = popup.highlight;
        look.highlight_text = popup.highlight_text;
        look.accent = popup.accent;
        look.field_background = popup.field_background;
        look.danger = theme.insecure_indicator;
        look.font_size = popup.font_size;
        look.scale = popup.scale;
        return look;
    }
    // What the reader did on the sheet, told to the requests.
    void act_on_key_sheet(KeySheetAction const& action)
    {
        std::uint64_t const id = key_sheet.id();
        switch (action.kind) {
        case KeySheetAction::Kind::None: break;
        case KeySheetAction::Kind::Cancel: security_keys->dismiss(id); break;
        case KeySheetAction::Kind::Pin: security_keys->answer_pin(id, action.pin); break;
        case KeySheetAction::Kind::Account: security_keys->choose_account(id, action.account); break;
        case KeySheetAction::Kind::Consent: security_keys->consent(id, action.allow); break;
        }
        dirty.mark();
    }
    // A request's sheet changed on a ceremony's thread: drawn again. The
    // key settings likewise; they end when a page's request comes, which
    // needs the keys.
    bool hear_security_keys()
    {
        bool settings = false;
        if (key_settings.shown() && security_keys->active() > 0) {
            key_settings.close();
            settings = true;
        }
        settings = key_settings.hear() || settings;
        if (settings)
            dirty.mark();
        std::uint64_t const now = security_keys->generation();
        if (now == key_sheet_seen)
            return settings;
        key_sheet_seen = now;
        dirty.mark();
        return true;
    }
    // The window's key settings (ui/KeySettings.h), opened from the main
    // menu; laid out under the toolbar at the menu button's edge.
    KeySettings key_settings;
    bool key_settings_up()
    {
        if (engine_self || !key_settings.shown())
            return false;
        ChromeLayout const c = layout_chrome();
        key_settings.layout(c.content, c.menu_button.right(), key_sheet_look());
        return true;
    }
    std::map<std::string, bool> notification_sites;
    bool notifications_available = false;
    std::function<void()> on_notification_sites_changed;
    struct ShownNotice {
        std::weak_ptr<Engine> engine; // whose page asked, where pages are in engines
        dom::Document const* document = nullptr; // and where they are not (compared, never read)
        std::uint64_t page_id = 0;
        std::string site;
        std::string tag;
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
    // Every page's IndexedDB storage, one per container and origin (keyed
    // as `storage` is), and the folder their files go under, if any.
    std::map<std::string, std::shared_ptr<idb::Storage>> indexed_db;
    std::string storage_directory;

    std::string address;
    bool address_focus = false;
    // A toolbar button the keyboard is on: Tab past the page's last stop
    // comes to the toolbar — its buttons and the address bar in the order
    // they stand — and past its last back into the page, Shift+Tab the
    // other way (ChromeStop: the toolbar's order).
    enum class ChromeStop { Back, Forward, Reload, Address, Star, Reader, Menu };
    std::optional<ChromeStop> chrome_focus;
    bool select_all = false;
    std::size_t caret = 0;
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
    };
    std::optional<OsDrag> os_drag;
    // The scrollbar thumb the left button took hold of, and where along it.
    struct BarDrag {
        dom::Element const* box = nullptr;
        bool vertical = true;
        float grab = 0;
    };
    std::optional<BarDrag> bar_drag;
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
    bool hardware_video_changed = false; // the reader turned the menu's switch, until the host takes it
    bool privacy_control_changed = false; // the same, for Global Privacy Control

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

        bool separator() const { return label.empty(); }
        bool choosable() const { return !separator() && enabled; }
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
    };
    std::vector<MenuLevel> menus;
    bool main_menu_open = false; // the open menu is the toolbar button's, which stays lit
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
    void note_frame_painted(std::optional<Rect> part)
    {
        ++frame_version;
        if (!part || frame_changed_whole) {
            frame_changed_whole = true;
            return;
        }
        if (frame_changed.is_empty()) {
            frame_changed = *part;
            return;
        }
        int const x0 = std::min(frame_changed.x, part->x);
        int const y0 = std::min(frame_changed.y, part->y);
        int const x1 = std::max(frame_changed.right(), part->right());
        int const y1 = std::max(frame_changed.bottom(), part->bottom());
        frame_changed = Rect { x0, y0, x1 - x0, y1 - y0 };
    }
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
        // Something the page shows may have changed, here: SASHFOLD_TRACE_DIRTY
        // names the place each time.
        void mark(std::source_location const where = std::source_location::current())
        {
            static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_DIRTY"); return asked && *asked && *asked != '0'; }();
            if (traced)
                std::cerr << "dirty: line " << where.line() << " (" << where.function_name() << ")\n";
            ++generation;
            value = true;
        }
        operator bool() const { return value; }
        void scrolled() { value = true; }
        // A change the kept bands' signatures see for themselves (styles
        // and layout brought up to date): painted, without the generation
        // moving.
        void covered() { value = true; }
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

    Impl(Loader& the_loader, Theme the_theme, int the_width, int the_height)
        : loader(the_loader)
        , theme(std::move(the_theme))
        , base_theme(theme)
        , width(std::max(the_width, 1))
        , height(std::max(the_height, 1))
        , frame(width, height, theme.chrome_background)
    {
        load_theme_pictures();
        add_blank_tab();
    }

    // An engine's shell: the page of one tab of another shell, at the
    // display's scale, with nothing of the chrome. The tab comes as the
    // shell has it — its container, the history it was given — and is drawn
    // here when it is the blank page every new tab begins as.
    Impl(Loader& the_loader, Theme the_theme, int the_width, int the_height, Engine& the_engine, float the_scale,
        Tab the_tab, bool blank)
        : engine_self(&the_engine)
        , loader(the_loader)
        , theme(the_theme.scaled(the_scale))
        , base_theme(std::move(the_theme))
        , scale(the_scale)
        , width(std::max(the_width, 1))
        , height(std::max(the_height, 1))
        , frame(width, height, theme.chrome_background)
    {
        tabs.push_back(std::move(the_tab));
        if (blank)
            render(tabs.front());
        sync_address();
    }

    // --- The engines -----------------------------------------------------------

    // The rectangle of the window an engine's page has: everything below
    // the chrome, the find bar included in the chrome.
    Rect page_rect() const { return layout_chrome().content; }

    // The engine a tab's page is in, made the first time it is asked for —
    // at the size and scale the page has now, holding the history the tab
    // came with (a session's, a closed tab's, a copied one's); null in a
    // shell that is whole.
    Engine* engine_of(Tab& tab)
    {
        if (!pages_in_engines)
            return nullptr;
        if (!tab.engine)
            tab.engine = make_engine(tab, page_rect());
        return tab.engine.get();
    }
    Engine const* engine_of(Tab const& tab) const { return pages_in_engines ? tab.engine.get() : nullptr; }
    std::shared_ptr<Engine> make_engine(Tab const& tab, Rect const& rect);
    // The shell that is an engine's page, made from what the engine was set
    // up with: on the engine's own thread.
    static std::unique_ptr<Browser> make_page(EngineSetup& setup, Engine& engine);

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
    FrontPage front_page() const
    {
        FrontPage front;
        Tab const* const tab = pages_in_engines ? active_tab() : nullptr;
        if (!tab || !tab->engine)
            return front;
        if (tab->engine->threaded)
            front.held = std::unique_lock<std::mutex>(tab->engine->turn);
        front.page = tab->engine->browser.get();
        return front;
    }

    // A job for the page in front whose doing is waited for: what a script
    // or an instrument asks and then reads the answer of.
    void call_front(std::function<void(Browser&)> const& job)
    {
        Tab* const tab = active_tab();
        Engine* const engine = tab ? engine_of(*tab) : nullptr;
        if (!engine)
            return;
        if (!engine->threaded) {
            ask(*tab, job);
            return;
        }
        struct Done {
            std::mutex mutex;
            std::condition_variable told;
            bool done = false;
        };
        std::shared_ptr<Done> const done = std::make_shared<Done>();
        ask(*tab, [job, done](Browser& page) {
            job(page);
            {
                std::lock_guard<std::mutex> const lock(done->mutex);
                done->done = true;
            }
            done->told.notify_one();
        });
        std::unique_lock<std::mutex> lock(done->mutex);
        done->told.wait(lock, [&done] { return done->done; });
        lock.unlock();
        hear_pages();
    }

    // The page in front paints itself, where something changed, and the
    // shell takes the picture: whole, or with only a video's frame new.
    void take_picture()
    {
        Tab* const tab = active_tab();
        if (!tab)
            return;
        tell_shown();
        if (page_threads) {
            // What the page's thread last published; nothing is asked for.
            Engine* const engine = engine_of(*tab);
            std::lock_guard<std::mutex> const lock(engine->mutex);
            if (engine != picture_of) {
                // Another tab's page is the one shown now: its picture as
                // it stands, which is none until it has painted once.
                picture_of = engine;
                shown_picture = engine->picture;
                shown_patches = engine->patches;
                shown_scroll = engine->scroll_picture;
                scroll_current = shown_scroll != nullptr;
                wheels_sent.clear();
                engine->pictures_taken = engine->pictures;
                engine->whole_pictures_taken = engine->whole_pictures;
                return;
            }
            if (engine->pictures != engine->pictures_taken) {
                content_dirty = true;
                if (engine->whole_pictures != engine->whole_pictures_taken)
                    content_whole = true;
                engine->pictures_taken = engine->pictures;
                engine->whole_pictures_taken = engine->whole_pictures;
                shown_picture = engine->picture;
                shown_patches = engine->patches;
                // A picture said without another to scroll (a video's new
                // frame painted alone) is ahead of the one there is.
                scroll_current = false;
            }
            if (shown_scroll != engine->scroll_picture) {
                shown_scroll = engine->scroll_picture;
                scroll_current = shown_scroll != nullptr;
                // The steps the page has taken are in its picture.
                while (shown_scroll && !wheels_sent.empty() && wheels_sent.front().first <= shown_scroll->wheels_applied)
                    wheels_sent.pop_front();
                content_dirty = true;
            }
            return;
        }
        ask(*tab, [](Browser& shell) {
            Impl& page = *shell.m_impl;
            Engine& engine = *page.engine_self;
            std::uint64_t const paints = page.profile.paints;
            std::uint64_t const video_paints = page.profile.video_paints;
            Bitmap const& painted = shell.frame();
            bool const whole = page.profile.paints != paints || !engine.picture;
            if (!whole && page.profile.video_paints == video_paints)
                return;
            engine.picture = std::make_shared<Bitmap const>(painted);
            ++engine.pictures;
            if (whole)
                ++engine.whole_pictures;
        });
        Engine& engine = *tab->engine;
        if (engine.pictures != engine.pictures_taken) {
            content_dirty = true;
            if (engine.whole_pictures != engine.whole_pictures_taken)
                content_whole = true;
            engine.pictures_taken = engine.pictures;
            engine.whole_pictures_taken = engine.whole_pictures;
        }
        shown_picture = engine.picture;
    }

    // A history entry as the chrome needs it: where, what it is called, how
    // far down — and not the page's bytes.
    static HistoryEntry without_page(HistoryEntry const& entry)
    {
        HistoryEntry bare;
        bare.url = entry.url;
        bare.final_url = entry.final_url;
        bare.title = entry.title;
        bare.content_type = entry.content_type;
        bare.status = entry.status;
        bare.from_cache = entry.from_cache;
        bare.internal = entry.internal;
        bare.error = entry.error;
        bare.scroll_y = entry.scroll_y;
        bare.unloaded = entry.unloaded;
        bare.pushed = entry.pushed;
        return bare;
    }

    // What this engine's page has to tell the shell it is a tab of.
    Said say()
    {
        Said said;
        Tab& tab = tabs.front();
        said.history.reserve(tab.history.size());
        for (HistoryEntry const& entry : tab.history)
            said.history.push_back(without_page(entry));
        said.index = tab.index;
        said.status = tab.status;
        said.favicon = tab.favicon;
        said.favicon_key = tab.favicon_key;
        said.navigating = tab.navigating.has_value()
            || std::any_of(pending.begin(), pending.end(), [](Pending const& load) { return load.tab == 0; });
        said.fullscreen = page_fullscreen();
        said.menu_open = !menus.empty();
        said.modal = said.menu_open || hints_active;
        said.find_status = find_status(tab);
        said.window_request = window_request;
        window_request = Browser::WindowRequest::None;
        if (bookmarks_known != bookmarks.changes()) {
            said.bookmarks = bookmarks;
            bookmarks_known = bookmarks.changes();
        }
        said.requests = std::move(shell_requests);
        shell_requests.clear();
        return said;
    }

    // The shell takes what a tab's engine said into its mirror of the tab.
    void hear(Tab& tab, Said said)
    {
        Engine& engine = *tab.engine;
        bool const front = &tab == active_tab();
        bool changed = tab.index != said.index || tab.history.size() != said.history.size() || tab.status != said.status
            || tab.favicon != said.favicon || tab.navigating.has_value() != said.navigating;
        for (std::size_t i = 0; !changed && i < said.history.size(); ++i) {
            HistoryEntry const& was = tab.history[i];
            HistoryEntry const& is = said.history[i];
            changed = was.title != is.title || was.internal != is.internal || was.error != is.error
                || was.unloaded != is.unloaded || was.url.serialize() != is.url.serialize()
                || was.final_url.serialize() != is.final_url.serialize();
        }
        tab.history = std::move(said.history);
        tab.index = said.index;
        tab.status = std::move(said.status);
        tab.favicon = std::move(said.favicon);
        tab.favicon_key = std::move(said.favicon_key);
        if (said.navigating) {
            Navigating on_its_way; // only that there is one: the load itself is the engine's
            tab.navigating = std::move(on_its_way);
        } else {
            tab.navigating.reset();
        }
        if (tab.page_fullscreen != said.fullscreen || tab.page_find_status != said.find_status
            || tab.page_menu_open != said.menu_open) {
            tab.page_fullscreen = said.fullscreen;
            tab.page_find_status = std::move(said.find_status);
            changed = true;
        }
        tab.page_modal = said.modal;
        tab.page_menu_open = said.menu_open;
        if (engine.threaded) {
            if (tab.page_cursor != said.cursor || tab.page_text_input != said.text_input_area)
                changed = true;
            tab.page_cursor = said.cursor;
            tab.page_text_input = said.text_input_area;
            tab.page_profile = said.profile;
            tab.page_account = said.account;
            tab.page_loading = said.loading;
        }
        if (said.window_request != Browser::WindowRequest::None && front)
            window_request = said.window_request;
        if (said.bookmarks) {
            bookmarks = std::move(*said.bookmarks);
            engine.bookmarks_told = bookmarks.changes();
            changed = true;
        }
        for (ShellRequest& request : said.requests)
            engine.requests.push_back(std::move(request));
        if (changed) {
            if (front)
                sync_address();
            dirty.mark();
        }
    }

    // A job for a tab's page, done in its engine; then what the page says
    // of itself is heard. The page is first told what of the shell's it
    // keeps a copy of and has not heard the last of.
    void ask(Tab& tab, std::function<void(Browser&)> const& job, bool a_move = false)
    {
        Engine* const engine = engine_of(tab);
        if (!engine)
            return;
        std::shared_ptr<Engine> const held = tab.engine; // the job may close its own tab
        // Its part of the window, and the display's scale, as they are now:
        // a page always knows the room it has, as a whole shell's does.
        Rect const rect = page_rect();
        if (engine->threaded) {
            // Handed to the page's thread, with what the page is to be told
            // first; nothing is waited for. A move of the pointer takes the
            // place of the move before it that the page has not got to.
            {
                std::lock_guard<std::mutex> const lock(engine->mutex);
                engine->told_rect = rect;
                engine->told_scale = scale;
                if (engine->bookmarks_told != bookmarks.changes()) {
                    engine->told_bookmarks = bookmarks;
                    engine->bookmarks_told = bookmarks.changes();
                }
                if (a_move && engine->last_job_is_a_move && !engine->jobs.empty())
                    engine->jobs.back() = job;
                else
                    engine->jobs.push_back(job);
                engine->last_job_is_a_move = a_move;
            }
            engine->wake.notify_one();
            return;
        }
        Impl& page = engine->page();
        if (engine->bookmarks_told != bookmarks.changes()) {
            page.bookmarks = bookmarks;
            page.bookmarks_known = bookmarks.changes();
            engine->bookmarks_told = bookmarks.changes();
        }
        page.take_room(rect, scale);
        job(*engine->browser);
        hear(tab, page.say());
    }

    // An engine's page takes the room it has in the window and the
    // display's scale, when either is not what it had.
    void take_room(Rect const& rect, float to_scale)
    {
        if (width == std::max(rect.width, 1) && height == std::max(rect.height, 1) && scale == to_scale)
            return;
        width = std::max(rect.width, 1);
        height = std::max(rect.height, 1);
        if (scale != to_scale) {
            scale = to_scale;
            theme = base_theme.scaled(scale);
        }
        dirty.mark();
    }

    // The loop of an engine that has a thread of its own: the page's shell
    // made here, then turn after turn what the window's loop did for a page
    // when it did everything — the jobs handed over, a step of loading, the
    // timers due, the page painted — and what the page says published for
    // the shell that keeps the chrome, which is woken to hear it.
    static void run_engine(std::shared_ptr<Engine> const self, std::shared_ptr<EngineSetup> const setup)
    {
        using steady = std::chrono::steady_clock;
        platform::MemoryWatch::add_page_thread(); // should memory run away, this thread says where it stood
        {
            std::lock_guard<std::mutex> const turn(self->turn);
            self->browser = make_page(*setup, *self);
            Impl& page = self->page();
            page.engine_weak = self;
            page.page_shown = setup->shown;
            page.downloads_directory = setup->downloads_directory;
            page.user_themes_directory = setup->user_themes_directory;
            page.theme_gallery_api = setup->theme_gallery_api;
            page.js_heap_limit = setup->js_heap_limit;
            page.newer_version = setup->newer_version;
            page.update_checks = setup->update_checks;
            page.update_waits = setup->update_waits;
            page.update_installs = setup->update_installs;
            page.notification_sites = setup->notification_sites;
            page.notifications_available = setup->notifications_available;
            page.worker_threads = setup->worker_threads;
            page.video_layers = setup->video_layers;
            page.in_layers = setup->in_layers;
            page.video_opener = setup->video_opener;
            page.containers = setup->containers;
            page.theme_presets = setup->theme_presets;
            page.bookmark_backups_directory = setup->bookmark_backups_directory;
            page.bookmark_sources_home = setup->bookmark_sources_home;
            page.clock = setup->clock;
            page.wall_clock = setup->wall_clock;
            page.window_active = setup->window_active;
            page.window_visible = setup->window_visible;
            page.caret_blinks = setup->caret_blinks;
            page.caret_blink_fixed = setup->caret_blink_fixed;
            page.spell = setup->spell;
            page.devtools_open = setup->devtools_open;
            page.find_open = setup->find_open;
            page.find_query = setup->find_query;
            page.bookmarks = std::move(setup->bookmarks);
            page.bookmarks_known = page.bookmarks.changes();
        }
        // No more pictures a second than a display shows.
        constexpr auto frame_interval = std::chrono::milliseconds(7);
        steady::time_point painted_at {};
        std::optional<steady::time_point> wake_at = steady::now();
        std::string said_before;
        // Made when the page first has a video to show; `composing` while
        // the picture last handed to it had one.
        std::unique_ptr<PageCompositor> compositor;
        bool composing = false;
        for (;;) {
            std::deque<std::function<void(Browser&)>> batch;
            Rect rect;
            float scale = 1;
            std::optional<Bookmarks> marks;
            {
                std::unique_lock<std::mutex> lock(self->mutex);
                auto const something = [&] { return self->stopping.load() || !self->jobs.empty() || self->poked; };
                if (wake_at)
                    self->wake.wait_until(lock, *wake_at, something);
                else
                    self->wake.wait(lock, something);
                if (self->stopping.load())
                    break;
                batch.swap(self->jobs);
                self->last_job_is_a_move = false;
                self->poked = false;
                rect = self->told_rect;
                scale = self->told_scale;
                marks = std::move(self->told_bookmarks);
                self->told_bookmarks.reset();
            }
            std::shared_ptr<Bitmap const> picture;
            std::vector<VideoLayer> layers;
            bool whole = false;
            bool hidden = false;
            Said said;
            std::string said_now;
            {
                std::lock_guard<std::mutex> const turn(self->turn);
                // SASHFOLD_TRACE_FRAMES: a turn of this thread of a quarter
                // of a second or more, and where it went — what the shell
                // waits on before it hears anything the page said.
                static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
                steady::time_point const began = steady::now();
                Impl& page = self->page();
                Profile const profile_before = page.profile;
                page.take_room(rect, scale);
                if (marks) {
                    page.bookmarks = std::move(*marks);
                    page.bookmarks_known = page.bookmarks.changes();
                }
                for (std::function<void(Browser&)> const& job : batch)
                    job(*self->browser);
                steady::time_point const jobs_done = steady::now();
                if (self->browser->load_ready())
                    self->browser->tick();
                self->browser->run_scripts();
                steady::time_point const scripts_done = steady::now();
                struct TurnReport {
                    bool traced;
                    steady::time_point began, jobs_done, scripts_done;
                    std::size_t jobs;
                    Profile const& before;
                    Profile const& after;
                    ~TurnReport()
                    {
                        steady::time_point const ended = steady::now();
                        auto const ms = [](steady::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
                        if (traced && ms(ended - began) >= 250)
                            std::cerr << "engine: " + trace_stamp() + "turn " + std::to_string(ms(ended - began)) + " ms — " + std::to_string(jobs)
                                    + " jobs " + std::to_string(ms(jobs_done - began)) + " ms, scripts " + std::to_string(ms(scripts_done - jobs_done))
                                    + " ms, paint and the rest " + std::to_string(ms(ended - scripts_done)) + " ms; of all of it "
                                    + std::to_string(after.restyles - before.restyles) + " restyles in " + std::to_string(after.restyle_ms - before.restyle_ms)
                                    + " ms (" + std::to_string(after.restyled_elements - before.restyled_elements) + " elements, "
                                    + std::to_string(after.whole_restyles - before.whole_restyles) + " whole), " + std::to_string(after.relayouts - before.relayouts)
                                    + " layouts in " + std::to_string(after.relayout_ms - before.relayout_ms) + " ms, sheets "
                                    + std::to_string(after.sheets_ms - before.sheets_ms) + " ms\n";
                    }
                } const report { traced, began, jobs_done, scripts_done, batch.size(), profile_before, page.profile };
                if (page.page_shown && self->browser->needs_paint() && steady::now() - painted_at >= frame_interval) {
                    std::uint64_t const paints = page.profile.paints;
                    std::uint64_t const video_paints = page.profile.video_paints;
                    Bitmap const& painted = self->browser->frame();
                    whole = page.profile.paints != paints;
                    if (whole || page.profile.video_paints != video_paints) {
                        picture = std::make_shared<Bitmap const>(painted);
                        if (whole) {
                            std::lock_guard<std::mutex> const lock(self->mutex);
                            self->scroll_picture = page.painted_scroll;
                        }
                        // Where the painting left a video's place open, and
                        // whose pictures go there.
                        Tab const& its = page.tabs.front();
                        if (!its.video_pipelines.empty()) {
                            ChromeLayout const c = page.layout_chrome();
                            for (paint::PaintedPicture const& placed : its.painted_pictures) {
                                auto const layer = its.video_pipelines.find(placed.bitmap);
                                if (layer == its.video_pipelines.end())
                                    continue;
                                layers.push_back({ Rect { c.content.x + placed.rect.x, c.content.y + placed.rect.y, placed.rect.width, placed.rect.height },
                                    Rect { c.content.x + placed.drawn.x, c.content.y + placed.drawn.y, placed.drawn.width, placed.drawn.height },
                                    layer->second });
                            }
                        }
                    }
                    painted_at = steady::now();
                }
                hidden = !page.page_shown;
                said = page.say();
                said.cursor = self->browser->cursor();
                said.text_input_area = page.page_shown ? self->browser->text_input_area() : std::nullopt;
                said.profile = page.profile;
                said.account = self->browser->engine_account();
                said.loading = self->browser->has_pending_load();
                said_now = page.said_in_short(said);
                // When the next turn is due: now, while there is a step of
                // loading to take or a picture owed; at the next timer; and
                // a moment on, while something is on its way.
                wake_at.reset();
                steady::time_point const now = steady::now();
                if (self->browser->load_ready()) {
                    wake_at = now;
                } else {
                    if (std::optional<double> const due = self->browser->next_timer_ms())
                        wake_at = now + std::chrono::microseconds(static_cast<long long>(std::max(0.0, *due) * 1000.0));
                    if (page.page_shown && self->browser->needs_paint()) {
                        steady::time_point const frame_at = painted_at + frame_interval;
                        if (!wake_at || frame_at < *wake_at)
                            wake_at = frame_at;
                    }
                    if (said.loading) {
                        steady::time_point const look_at = now + std::chrono::milliseconds(8);
                        if (!wake_at || look_at < *wake_at)
                            wake_at = look_at;
                    }
                }
            }
            // A page with a video in it is said by its compositor, which
            // puts the video's pictures on it as they come due — now, and
            // for as long as this thread is kept by the turn after this.
            // Once there is a compositor every picture goes through it, so
            // that they are said in the order they were painted. A page
            // that is not shown has nothing put on it.
            if (picture && (compositor || !layers.empty())) {
                if (!compositor) {
                    compositor = std::make_unique<PageCompositor>(
                        [engine = self.get()](std::shared_ptr<Bitmap const> page, std::shared_ptr<PicturePatches const> patches,
                            bool page_is_new, bool painted_whole) {
                            {
                                std::lock_guard<std::mutex> const lock(engine->mutex);
                                engine->picture = std::move(page);
                                engine->patches = std::move(patches);
                                ++engine->pictures;
                                if (page_is_new && painted_whole)
                                    ++engine->whole_pictures;
                            }
                            if (engine->wake_shell)
                                engine->wake_shell();
                        },
                        // Where the shell draws layers, a video's frame is
                        // scaled into its place by the window's compositor.
                        self->page().in_layers);
                }
                composing = !layers.empty();
                compositor->submit(std::move(picture), std::move(layers), whole);
                picture = nullptr;
            } else if (hidden && composing) {
                compositor->submit(nullptr, {}, false);
                composing = false;
            }
            // Said when it is news: another picture, something asked of the
            // shell, or words that differ from the last said.
            bool const news = picture || !said.requests.empty() || said.bookmarks
                || said.window_request != Browser::WindowRequest::None || said_now != said_before;
            if (!news)
                continue;
            said_before = std::move(said_now);
            {
                std::lock_guard<std::mutex> const lock(self->mutex);
                // What the shell has not heard yet is kept: the requests in
                // order, the last the window was asked for, the bookmarks.
                for (ShellRequest& request : self->said.requests)
                    said.requests.insert(said.requests.begin() + (&request - self->said.requests.data()), std::move(request));
                if (said.window_request == Browser::WindowRequest::None)
                    said.window_request = self->said.window_request;
                if (!said.bookmarks && self->said.bookmarks)
                    said.bookmarks = std::move(self->said.bookmarks);
                self->said = std::move(said);
                self->said_new = true;
                if (picture) {
                    self->picture = std::move(picture);
                    self->patches = nullptr;
                    ++self->pictures;
                    if (whole)
                        ++self->whole_pictures;
                }
            }
            if (self->wake_shell)
                self->wake_shell();
        }
        compositor.reset(); // its thread ends before the page whose pictures it shows
        // The page ends where it lived. A tab that was closed leaves its
        // history, with its pages, for whoever asks it back.
        {
            std::lock_guard<std::mutex> const turn(self->turn);
            std::shared_ptr<KeptHistory> leave;
            {
                std::lock_guard<std::mutex> const lock(self->mutex);
                leave = self->leave_history;
            }
            if (leave) {
                Tab& its = self->page().tabs.front();
                if (HistoryEntry* const entry = its.current())
                    entry->scroll_y = its.scroll_y;
                std::lock_guard<std::mutex> const lock(leave->mutex);
                leave->history = std::move(its.history);
                leave->ready = true;
            }
            self->browser.reset();
        }
        platform::MemoryWatch::remove_page_thread();
        std::lock_guard<std::mutex> const lock(self->mutex);
        self->finished = true;
    }

    // What a page said, in short: what decides whether it is worth waking
    // the shell to hear it again.
    std::string said_in_short(Said const& said) const
    {
        std::string words = std::to_string(said.index) + '/' + std::to_string(said.history.size()) + '\n' + said.status + '\n'
            + said.find_status + '\n' + said.favicon_key + '\n';
        if (said.index < said.history.size()) {
            HistoryEntry const& entry = said.history[said.index];
            words += entry.url.serialize() + '\n' + entry.final_url.serialize() + '\n' + entry.title + '\n' + entry.error + '\n';
        }
        words += std::to_string(said.navigating) + std::to_string(said.fullscreen) + std::to_string(said.modal)
            + std::to_string(said.menu_open) + std::to_string(said.loading) + std::to_string(static_cast<int>(said.cursor));
        if (said.text_input_area) {
            words += ' ' + std::to_string(said.text_input_area->x) + ',' + std::to_string(said.text_input_area->y) + ','
                + std::to_string(said.text_input_area->height);
        }
        return words;
    }

    // The shell hears what its tabs' pages have said since it last did, and
    // lets go of the engines whose threads have ended.
    void hear_pages()
    {
        if (!page_threads)
            return;
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            Engine* const engine = tabs[i].engine.get();
            if (!engine || !engine->threaded)
                continue;
            std::optional<Said> said;
            std::optional<bool> fullscreen_now;
            {
                std::lock_guard<std::mutex> const lock(engine->mutex);
                if (engine->said_new) {
                    said = std::move(engine->said);
                    engine->said = Said {};
                    engine->said_new = false;
                }
                fullscreen_now = engine->fullscreen_now;
                engine->fullscreen_now.reset();
            }
            if (said)
                hear(tabs[i], std::move(*said));
            // Full screen comes and goes as soon as the page says so: the
            // window asks for the screen, or gives it back, and the page is
            // given the room while it is still answering the change. Heard
            // after what the page said at the end of its last turn, which
            // came before it.
            if (fullscreen_now) {
                Tab& tab = tabs[i];
                tab.page_fullscreen = *fullscreen_now;
                if (&tab == active_tab())
                    window_request = *fullscreen_now ? Browser::WindowRequest::EnterFullscreen : Browser::WindowRequest::ExitFullscreen;
                dirty.mark();
            }
        }
        std::erase_if(leaving, [](std::shared_ptr<Engine> const& engine) {
            {
                std::lock_guard<std::mutex> const lock(engine->mutex);
                if (!engine->finished)
                    return false;
            }
            // (The thread's body holds the engine: let go with the thread.)
            engine->thread->join();
            engine->thread.reset();
            return true;
        });
    }

    // An engine's thread is told to end, and ends when its page's turn does:
    // a script that is running is stopped at its next look (should_stop).
    void stop_engine(std::shared_ptr<Engine> const& engine)
    {
        if (!engine || !engine->threaded)
            return;
        {
            std::lock_guard<std::mutex> const lock(page_wakes->mutex);
            std::erase_if(page_wakes->engines,
                [&engine](std::weak_ptr<Engine> const& listed) { return listed.expired() || listed.lock() == engine; });
        }
        engine->stopping.store(true);
        {
            std::lock_guard<std::mutex> const lock(engine->mutex);
        }
        engine->wake.notify_one();
        leaving.push_back(engine);
    }

    // Every engine's thread ended and waited for: the shell is going, and
    // what the pages share is its.
    void end_engines()
    {
        for (Tab& tab : tabs) {
            stop_engine(tab.engine);
            tab.engine.reset();
        }
        for (std::shared_ptr<Engine> const& engine : leaving) {
            engine->thread->join();
            engine->thread.reset(); // its body holds the engine
        }
        leaving.clear();
    }

    ~Impl()
    {
        // A page's engine ending is its tab gone (or the browser): the same
        // as close_tab says to the windows it is tied to.
        for (Tab const& tab : tabs) {
            if (tab.opener_link)
                bindings::opened_window_closed(*tab.opener_link);
            for (std::shared_ptr<bindings::OpenerLink> const& link : tab.opened_links)
                bindings::opener_window_closed(*link);
        }
        // A clipboard read still out finds no one to wake.
        {
            std::lock_guard const lock(wake_sink->mutex);
            wake_sink->wake = nullptr;
        }
        end_engines();
    }

    // The same for the tab in front, with the page's place in the window:
    // the job is given the window point (0, 0) of the page's own.
    void ask_front(std::function<void(Browser&)> const& job)
    {
        // Behind a clipboard read that is out, in the order asked: a key
        // after Ctrl+V is the page's after the paste.
        if (!deferred.empty()) {
            deferred.push_back({ nullptr, [this, job](std::optional<platform::ClipboardContent>) { ask_front_now(job); } });
            return;
        }
        ask_front_now(job);
    }
    void ask_front_now(std::function<void(Browser&)> const& job)
    {
        if (Tab* const tab = active_tab())
            ask(*tab, job);
    }

    // What the page at a window point is asked about is asked at the point
    // of its own frame: the window's, less where the page begins.
    std::pair<int, int> to_page(int x, int y) const
    {
        Rect const rect = page_rect();
        return { x - rect.x, y - rect.y };
    }

    // An engine's page asks its shell for something only the shell can do —
    // a tab opened, a theme put on — which is done when the shell next takes
    // a step of loading, as a window a page asks for always was.
    void ask_shell(ShellRequest request) { shell_requests.push_back(std::move(request)); }

    // The shell does the oldest thing its tabs' pages have asked of it;
    // false when there is none.
    bool do_page_request()
    {
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            Engine* const engine = tabs[i].engine.get();
            if (!engine || engine->requests.empty())
                continue;
            ShellRequest const request = std::move(engine->requests.front());
            engine->requests.erase(engine->requests.begin());
            request(*this, i);
            return true;
        }
        return false;
    }

    bool page_requests_waiting() const
    {
        return std::any_of(tabs.begin(), tabs.end(),
            [](Tab const& tab) { return tab.engine && !tab.engine->requests.empty(); });
    }

    // Each page is told whether it is the one shown, when that has changed:
    // the tab in front's is, and draws itself again for having been away.
    void tell_shown()
    {
        if (!pages_in_engines)
            return;
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            Engine* const engine = tabs[i].engine.get();
            bool const shown = i == active;
            if (!engine || engine->shown_told == shown)
                continue;
            engine->shown_told = shown;
            ask(tabs[i], [shown](Browser& shell) {
                shell.m_impl->page_shown = shown;
                shell.m_impl->dirty.mark();
            });
        }
    }

    // What the shell has to say of a tab, in the words at its page's foot —
    // which a page in an engine draws, and so is told.
    void say_status(Tab& tab, std::string words)
    {
        if (pages_in_engines) {
            ask(tab, [words](Browser& shell) {
                shell.m_impl->tabs.front().status = words;
                shell.m_impl->dirty.mark();
            });
            return;
        }
        tab.status = std::move(words);
    }

    // Every tab's page is told: a theme, a setting the pages keep a copy of.
    void tell_pages(std::function<void(Browser&)> const& job)
    {
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            if (tabs[i].engine)
                ask(tabs[i], job);
        }
    }

    // A tab's history with its pages' bytes, which only the engine holds:
    // what a closed tab keeps and a copied tab starts with.
    std::vector<HistoryEntry> history_with_pages(Tab& tab)
    {
        if (Engine* const engine = pages_in_engines ? tab.engine.get() : nullptr; engine && engine->threaded) {
            // The pages' bytes are the page's thread's: what the shell has
            // is where each entry is, and an entry without its page is
            // fetched again when it is shown.
            std::vector<HistoryEntry> bare = tab.history;
            for (HistoryEntry& entry : bare) {
                if (entry.bytes.empty() && !is_about_blank(entry.url))
                    entry.unloaded = true;
            }
            return bare;
        } else if (engine) {
            Tab& its = engine->page().tabs.front();
            if (HistoryEntry* const entry = its.current())
                entry->scroll_y = its.scroll_y;
            return its.history;
        }
        return tab.history;
    }

    // An engine that is going leaves what it counted with the shell.
    void retire(Tab& tab)
    {
        if (!tab.engine)
            return;
        if (tab.engine->threaded) {
            add_page_profile(retired_profile, tab.page_profile);
            stop_engine(tab.engine);
        } else {
            add_page_profile(retired_profile, tab.engine->page().profile);
        }
        if (tab.engine.get() == picture_of || &tab == active_tab()) {
            picture_of = nullptr;
            shown_picture.reset();
            shown_patches.reset();
        }
        tab.engine.reset();
    }

    // The page in front, on a thread of its own, is told the room it has
    // when the window's size or scale — or the chrome's height — has changed
    // and nothing else has been asked of it since.
    void tell_room()
    {
        Tab* const tab = page_threads ? active_tab() : nullptr;
        Engine* const engine = tab ? tab->engine.get() : nullptr;
        if (!engine)
            return;
        Rect const rect = page_rect();
        bool stale = false;
        {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            stale = engine->told_rect != rect || engine->told_scale != scale;
        }
        if (stale)
            ask(*tab, [](Browser&) { });
    }

    static void add_page_profile(Profile& sum, Profile const& page)
    {
        sum.restyles += page.restyles;
        sum.restyled_elements += page.restyled_elements;
        sum.whole_restyles += page.whole_restyles;
        sum.relayouts += page.relayouts;
        sum.layouts_kept += page.layouts_kept;
        sum.video_paints += page.video_paints;
        sum.video_paint_ms += page.video_paint_ms;
        sum.sheet_collections += page.sheet_collections;
        sum.sheet_decodes += page.sheet_decodes;
        sum.fonts_asked += page.fonts_asked;
        sum.commit_ms += page.commit_ms;
        sum.sheets_ms += page.sheets_ms;
        sum.fonts_ms += page.fonts_ms;
        sum.style_compile_ms += page.style_compile_ms;
        sum.images_ms += page.images_ms;
        sum.restyle_ms += page.restyle_ms;
        sum.relayout_ms += page.relayout_ms;
        sum.frames_ms += page.frames_ms;
        sum.paint_ms += page.paint_ms;
        sum.scroll_paint_ms += page.scroll_paint_ms;
        sum.scroll_strip_paints += page.scroll_strip_paints;
        sum.plane_probes += page.plane_probes;
        sum.plane_paints += page.plane_paints;
        sum.paints_with_planes += page.paints_with_planes;
        sum.view_band_paints += page.view_band_paints;
        sum.view_band_reuses += page.view_band_reuses;
        sum.band_sign_ms += page.band_sign_ms;
    }

    // What the shell and its tabs' pages have done between them.
    Profile const& whole_profile() const
    {
        if (!pages_in_engines)
            return profile;
        reported_profile = profile;
        add_page_profile(reported_profile, retired_profile);
        for (Tab const& tab : tabs) {
            if (tab.engine)
                add_page_profile(reported_profile, tab.engine->threaded ? tab.page_profile : tab.engine->page().profile);
        }
        return reported_profile;
    }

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

    static HistoryEntry blank_entry()
    {
        HistoryEntry entry;
        entry.url = *net::parse_url("about:blank");
        entry.final_url = entry.url;
        entry.content_type = "text/html";
        entry.status = 200;
        return entry;
    }

    void add_blank_tab(std::string container = {})
    {
        Tab tab;
        tab.container = std::move(container);
        tab.history.push_back(blank_entry());
        std::size_t const at = insert_tab(tabs.size(), std::move(tab), true);
        render(tabs[at]);
        sync_address();
    }

    // A tab put into the strip at a place, in front or behind the one that
    // is. Whatever names a tab by where it stands — a load under way, the
    // tab in front — moves along with the tabs pushed right. Returns where
    // it stands.
    std::size_t insert_tab(std::size_t position, Tab tab, bool to_front)
    {
        close_menus(); // a tab's menu names its tab by where it stood
        position = std::min(position, tabs.size());
        bool const first = tabs.empty();
        tabs.insert(tabs.begin() + static_cast<std::ptrdiff_t>(position), std::move(tab));
        for (Pending& load : pending) {
            if (load.tab >= position)
                ++load.tab;
        }
        for (PendingWindow& window : pending_windows) {
            if (window.opener >= position)
                ++window.opener;
        }
        if (to_front || first) {
            active = position;
            opened_beside = 0;
        } else if (active >= position) {
            ++active;
        }
        dirty.mark();
        return position;
    }

    // --- Containers -----------------------------------------------------------

    Browser::Container const* container_named(std::string_view name) const
    {
        if (name.empty())
            return nullptr;
        for (Browser::Container const& container : containers)
            if (container.name == name)
                return &container;
        return nullptr;
    }

    // The container after the active tab's, in the order offered; after
    // the last comes the default.
    std::string next_container() const
    {
        Tab const* const tab = active_tab();
        if (!tab || containers.empty())
            return {};
        if (tab->container.empty())
            return containers.front().name;
        for (std::size_t i = 0; i < containers.size(); ++i) {
            if (containers[i].name == tab->container)
                return i + 1 < containers.size() ? containers[i + 1].name : std::string();
        }
        return containers.front().name;
    }

    // --- Storage ----------------------------------------------------------------

    static std::string storage_key(std::string_view container, std::string_view origin)
    {
        return std::string(container) + "\n" + std::string(origin);
    }

    bindings::StorageArea* storage_area(std::string_view container, std::string_view origin)
    {
        // The areas are the shell's, shared by every tab's page.
        if (engine_self)
            return engine_self->shell->storage_area(container, origin);
        std::lock_guard<std::mutex> const lock(stores_mutex);
        return &storage[storage_key(container, origin)];
    }

    // A name for a folder that says which origin and container it is for:
    // the origin's letters, digits, '.' and '-' as they are, the rest
    // percent-encoded, and a container's name after a '^'.
    static std::string storage_folder_name(std::string_view container, std::string_view origin)
    {
        auto const encode = [](std::string_view text) {
            static constexpr char hex[] = "0123456789ABCDEF";
            std::string out;
            for (char const c : text) {
                auto const byte = static_cast<unsigned char>(c);
                if (is_ascii_alphanumeric(byte) || byte == '.' || byte == '-') {
                    out.push_back(c);
                } else {
                    out.push_back('%');
                    out.push_back(hex[byte >> 4]);
                    out.push_back(hex[byte & 0xF]);
                }
            }
            return out;
        };
        std::string name = encode(origin);
        if (!container.empty())
            name += "^" + encode(container);
        return name;
    }

    std::shared_ptr<idb::Storage> indexed_db_storage(std::string_view container, std::string_view origin)
    {
        if (engine_self)
            return engine_self->shell->indexed_db_storage(container, origin);
        std::lock_guard<std::mutex> const lock(stores_mutex);
        std::shared_ptr<idb::Storage>& kept = indexed_db[storage_key(container, origin)];
        if (!kept) {
            std::filesystem::path directory;
            if (!storage_directory.empty())
                directory = std::filesystem::path(storage_directory) / storage_folder_name(container, origin) / "indexeddb";
            kept = std::make_shared<idb::Storage>(directory);
        }
        return kept;
    }

    std::string storage_json() const
    {
        std::string out = "{\n  \"version\": 1,\n  \"areas\": [\n";
        bool first = true;
        // (The areas are the pages' too, which may be on threads of their own.)
        std::scoped_lock const lock(stores_mutex, bindings::storage_areas_mutex());
        for (auto const& [key, area] : storage) {
            if (area.items.empty())
                continue;
            std::size_t const newline = key.find('\n');
            std::string const container = key.substr(0, newline);
            std::string const origin = newline == std::string::npos ? std::string() : key.substr(newline + 1);
            out += first ? "    {" : ",\n    {";
            first = false;
            out += "\"container\": " + json_quoted(container) + ", \"origin\": " + json_quoted(origin) + ", \"items\": [";
            for (std::size_t i = 0; i < area.items.size(); ++i) {
                out += i == 0 ? "\n      [" : ",\n      [";
                out += json_quoted(area.items[i].first) + ", " + json_quoted(area.items[i].second) + "]";
            }
            out += area.items.empty() ? "]}" : "\n    ]}";
        }
        out += first ? "  ]\n}\n" : "\n  ]\n}\n";
        return out;
    }

    bool restore_storage(std::string_view text)
    {
        std::optional<JsonValue> const parsed = JsonValue::parse(text);
        if (!parsed || !parsed->is_object())
            return false;
        JsonValue const* const areas = parsed->get("areas");
        if (!areas || !areas->is_array())
            return false;
        for (JsonValue const& area_value : areas->as_array()) {
            if (!area_value.is_object())
                continue;
            JsonValue const* const origin = area_value.get("origin");
            JsonValue const* const items = area_value.get("items");
            if (!origin || !origin->is_string() || !items || !items->is_array())
                continue;
            std::string container;
            if (JsonValue const* const name = area_value.get("container"); name && name->is_string())
                container = name->as_string();
            bindings::StorageArea& area = *storage_area(container, origin->as_string());
            std::lock_guard<std::mutex> const lock(bindings::storage_areas_mutex());
            for (JsonValue const& item : items->as_array()) {
                if (!item.is_array() || item.as_array().size() != 2 || !item.as_array()[0].is_string()
                    || !item.as_array()[1].is_string())
                    continue;
                std::string const& key = item.as_array()[0].as_string();
                bool replaced = false;
                for (auto& [existing, value] : area.items) {
                    if (existing == key) {
                        value = item.as_array()[1].as_string();
                        replaced = true;
                    }
                }
                if (!replaced)
                    area.items.emplace_back(key, item.as_array()[1].as_string());
            }
        }
        return true;
    }

    std::uint64_t storage_changes() const
    {
        std::uint64_t total = 0;
        std::scoped_lock const lock(stores_mutex, bindings::storage_areas_mutex());
        for (auto const& [key, area] : storage)
            total += area.changes;
        return total;
    }

    // --- Sessions -------------------------------------------------------------

    static std::string json_quoted(std::string_view text)
    {
        std::string out = "\"";
        for (char const ch : text) {
            auto const c = static_cast<unsigned char>(ch);
            if (c == '"')
                out += "\\\"";
            else if (c == '\\')
                out += "\\\\";
            else if (c == '\n')
                out += "\\n";
            else if (c == '\r')
                out += "\\r";
            else if (c == '\t')
                out += "\\t";
            else if (c < 0x20) {
                char buffer[8];
                std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(c));
                out += buffer;
            } else {
                out += ch;
            }
        }
        out += '"';
        return out;
    }

    std::string session_json() const
    {
        std::string out = "{\n  \"version\": 1,\n  \"active\": " + std::to_string(std::min(active, tabs.empty() ? 0 : tabs.size() - 1))
            + ",\n  \"tabs\": [\n";
        // A tab as the session writes one: where it is in its history, its
        // container, `more` of its own, and every entry of the history.
        auto const write_tab = [&out](std::size_t index, std::string const& container, std::string const& more,
                                   std::vector<HistoryEntry> const& history, bool last) {
            out += "    {\"index\": " + std::to_string(index) + ", \"container\": " + json_quoted(container) + more
                + ", \"entries\": [\n";
            for (std::size_t e = 0; e < history.size(); ++e) {
                HistoryEntry const& entry = history[e];
                out += "      {\"url\": " + json_quoted(entry.url.serialize()) + ", \"final_url\": "
                    + json_quoted(entry.final_url.serialize()) + ", \"title\": " + json_quoted(entry.title)
                    + ", \"scroll\": " + std::to_string(entry.scroll_y) + "}";
                out += e + 1 < history.size() ? ",\n" : "\n";
            }
            out += "    ]}";
            out += last ? "\n" : ",\n";
        };
        std::string const pinned_member = ", \"pinned\": true"; // written for a pinned tab, and only for one
        for (std::size_t t = 0; t < tabs.size(); ++t)
            write_tab(tabs[t].index, tabs[t].container, tabs[t].pinned ? pinned_member : std::string(), tabs[t].history,
                t + 1 == tabs.size());
        out += "  ]";
        // The tabs closed last, the newest last, each with where it stood:
        // Ctrl+Shift+T brings them back after a restart as before it.
        if (!closed_tabs.empty()) {
            out += ",\n  \"closed\": [\n";
            for (std::size_t t = 0; t < closed_tabs.size(); ++t) {
                ClosedTab const& closed = closed_tabs[t];
                write_tab(closed.index, closed.container,
                    ", \"position\": " + std::to_string(closed.position) + (closed.pinned ? pinned_member : std::string()),
                    closed.history, t + 1 == closed_tabs.size());
            }
            out += "  ]";
        }
        out += "\n}\n";
        return out;
    }

    // The tabs a session describes, or none when the text is not one. An
    // entry comes back unloaded — its page fetched again when shown — but
    // for about:blank, which is nothing to fetch.
    // `list` names which of the session's lists: its open tabs, or the ones
    // closed last, whose places in the strip go to `positions`.
    static std::vector<Tab> tabs_of_session(JsonValue const& session, std::string_view list = "tabs",
        std::vector<std::size_t>* positions = nullptr)
    {
        std::vector<Tab> restored;
        JsonValue const* const tabs_value = session.get(list);
        if (!tabs_value || !tabs_value->is_array())
            return restored;
        for (JsonValue const& tab_value : tabs_value->as_array()) {
            JsonValue const* const entries = tab_value.is_object() ? tab_value.get("entries") : nullptr;
            if (!entries || !entries->is_array())
                continue;
            Tab tab;
            for (JsonValue const& entry_value : entries->as_array()) {
                JsonValue const* const url_value = entry_value.is_object() ? entry_value.get("url") : nullptr;
                if (!url_value || !url_value->is_string())
                    continue;
                std::optional<net::Url> const url = net::parse_url(url_value->as_string());
                if (!url)
                    continue;
                HistoryEntry entry = is_about_blank(*url) ? blank_entry() : HistoryEntry {};
                entry.url = *url;
                entry.final_url = *url;
                entry.unloaded = !is_about_blank(*url);
                if (JsonValue const* const final = entry_value.get("final_url"); final && final->is_string()) {
                    if (std::optional<net::Url> const parsed = net::parse_url(final->as_string()))
                        entry.final_url = *parsed;
                }
                if (JsonValue const* const title = entry_value.get("title"); title && title->is_string())
                    entry.title = title->as_string();
                if (JsonValue const* const scroll = entry_value.get("scroll"); scroll && scroll->is_number())
                    entry.scroll_y = std::max(0, static_cast<int>(std::min(scroll->as_number(), 1.0e9)));
                tab.history.push_back(std::move(entry));
            }
            if (tab.history.empty())
                continue;
            tab.index = tab.history.size() - 1;
            if (JsonValue const* const index = tab_value.get("index"); index && index->is_number() && index->as_number() >= 0)
                tab.index = std::min(static_cast<std::size_t>(index->as_number()), tab.history.size() - 1);
            if (JsonValue const* const container = tab_value.get("container"); container && container->is_string())
                tab.container = container->as_string();
            if (JsonValue const* const pinned = tab_value.get("pinned"); pinned && pinned->is_bool())
                tab.pinned = pinned->as_bool();
            tab.scroll_y = tab.history[tab.index].scroll_y;
            restored.push_back(std::move(tab));
            if (positions) {
                JsonValue const* const position = tab_value.get("position");
                positions->push_back(position && position->is_number() && position->as_number() >= 0
                        ? static_cast<std::size_t>(std::min(position->as_number(), 1.0e6))
                        : 0);
            }
        }
        return restored;
    }

    bool restore_session(std::string_view text)
    {
        std::optional<JsonValue> const session = JsonValue::parse(text);
        if (!session || !session->is_object())
            return false;
        std::vector<Tab> restored = tabs_of_session(*session);
        if (restored.empty())
            return false;
        // The old tabs go, their loads with them; the find bar and the
        // hints belonged to pages that are gone.
        pending.clear();
        blur_address();
        find_open = false;
        find_focus = false;
        hints_active = false;
        hints.clear();
        menus.clear();
        main_menu_open = false;
        for (Tab& tab : tabs)
            retire(tab); // the engines of the tabs that go
        tabs = std::move(restored);
        active = 0;
        opened_beside = 0;
        if (JsonValue const* const active_value = session->get("active"); active_value && active_value->is_number() && active_value->as_number() >= 0)
            active = std::min(static_cast<std::size_t>(active_value->as_number()), tabs.size() - 1);
        // The pinned tabs are the strip's first, whatever order a file says:
        // each one found after a tab that is not pinned moves up to the row.
        // (Nothing is drawn or loading yet: the tabs move, and the one in
        // front is followed; there is nothing else to tell.)
        std::size_t row = 0;
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            if (!tabs[i].pinned)
                continue;
            if (i != row) {
                std::rotate(tabs.begin() + static_cast<std::ptrdiff_t>(row), tabs.begin() + static_cast<std::ptrdiff_t>(i),
                    tabs.begin() + static_cast<std::ptrdiff_t>(i) + 1);
                if (active == i)
                    active = row;
                else if (active >= row && active < i)
                    ++active;
            }
            ++row;
        }
        // The tabs closed last come over too, the newest of them kept when
        // the file lists more than are kept.
        closed_tabs.clear();
        std::vector<std::size_t> positions;
        std::vector<Tab> closed = tabs_of_session(*session, "closed", &positions);
        std::size_t const from = closed.size() > closed_tabs_kept ? closed.size() - closed_tabs_kept : 0;
        for (std::size_t i = from; i < closed.size(); ++i)
            closed_tabs.push_back(ClosedTab { std::move(closed[i].history), closed[i].index,
                std::move(closed[i].container), positions[i], nullptr, {}, closed[i].pinned });
        // The active tab shows at once — its title until its page arrives —
        // and its page is queued like a navigation; the others wait to be
        // shown.
        render(tabs[active]);
        ensure_loaded(active);
        sync_address();
        refresh_hover();
        dirty.mark();
        return true;
    }

    // A tab whose current entry a session restored fetches its page the
    // first time the tab is shown: queued like a navigation, replacing the
    // entry, its scroll position kept.
    void ensure_loaded(std::size_t index)
    {
        if (index >= tabs.size())
            return;
        HistoryEntry const* const entry = tabs[index].current();
        if (entry && entry->unloaded)
            queue(index, entry->url, Mode::Replace);
    }

    std::string display_url(HistoryEntry const& entry) const
    {
        if (is_about_blank(entry.url) || is_about_newtab(entry.url))
            return {};
        if (entry.internal && !entry.error.empty())
            return entry.url.serialize();
        return entry.final_url.serialize();
    }

    std::string tab_title(Tab const& tab) const
    {
        HistoryEntry const* const entry = tab.current();
        if (!entry)
            return "New Tab";
        if (!entry->title.empty())
            return entry->title;
        std::string const url = display_url(*entry);
        return url.empty() ? "New Tab" : url;
    }

    void sync_address()
    {
        if (address_focus)
            return;
        Tab const* const tab = active_tab();
        HistoryEntry const* const entry = tab ? tab->current() : nullptr;
        address = entry ? display_url(*entry) : std::string();
        caret = address.size();
        select_all = false;
    }

    // A key while the question bar has the keyboard: the arrows and Tab go
    // from answer to answer, Enter or Space gives the one it is on, Escape
    // closes the bar unanswered (as its close button does); nothing reaches
    // the page meanwhile.
    void question_key(platform::KeyEvent const& key)
    {
        using platform::Key;
        int const at = question_focus.value_or(0);
        bool const back = key.key == Key::Left || (key.key == Key::Tab && key.shift);
        bool const on = key.key == Key::Right || (key.key == Key::Tab && !key.shift);
        if (back || on) {
            question_focus = (at + (back ? 2 : 1)) % 3;
            dirty.mark();
        } else if (key.key == Key::Enter || key.key == Key::Space || key.key == Key::Escape) {
            question_focus.reset();
            std::optional<bool> const answer = key.key == Key::Escape || at == 2 ? std::nullopt : std::optional<bool>(at == 0);
            answer_notification_question(active, answer);
        }
    }

    void focus_address(bool select_everything)
    {
        question_focus.reset();
        find_focus = false;
        chrome_focus.reset();
        address_focus = true;
        select_all = select_everything && !address.empty();
        caret = address.size();
        dirty.mark();
    }

    void blur_address()
    {
        if (!address_focus)
            return;
        address_focus = false;
        select_all = false;
        dirty.mark();
    }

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
    static std::string site_shown(std::string const& site)
    {
        if (site == "file://")
            return "A file on this computer";
        std::size_t const scheme_end = site.find("://");
        return scheme_end == std::string::npos ? site : site.substr(scheme_end + 3);
    }

    // What the reader has said of `site`, as a page reads it.
    std::string notification_state(std::string const& site) const
    {
        if (!notifications_available)
            return "denied";
        auto const found = notification_sites.find(site);
        if (found == notification_sites.end())
            return "default";
        return found->second ? "granted" : "denied";
    }

    // The question a tab is asking: its page asked, and the tab is still
    // on that site. Null when it asks none.
    std::string const* notification_question(Tab const& tab) const
    {
        if (tab.permission_ask.empty())
            return nullptr;
        HistoryEntry const* const entry = tab.current();
        if (!entry || notification_site(entry->final_url) != tab.permission_ask)
            return nullptr;
        return &tab.permission_ask;
    }

    // A page asks the reader, for its site.
    void ask_about_notifications(dom::Document const* document, std::string const& site)
    {
        if (engine_self) {
            ask_shell([site](Impl& shell, std::size_t tab) { shell.show_notification_question(tab, site); });
            return;
        }
        if (Tab const* const owner = tab_of(document))
            show_notification_question(index_of(*owner), site);
    }

    void show_notification_question(std::size_t tab, std::string const& site)
    {
        if (tab >= tabs.size())
            return;
        // Answered since the page read it — in another tab of the site's —
        // or there is no notifier after all: the page has the answer now.
        if (!notifications_available || notification_sites.contains(site)) {
            answer_page(tabs[tab], site, notification_state(site));
            return;
        }
        tabs[tab].permission_ask = site;
        dirty.mark();
    }

    // The reader's answer to the question tab `tab` asks: allowed, blocked,
    // or — the bar closed — neither, and the page may ask again.
    void answer_notification_question(std::size_t tab, std::optional<bool> allowed)
    {
        if (tab >= tabs.size() || tabs[tab].permission_ask.empty())
            return;
        std::string const site = std::exchange(tabs[tab].permission_ask, {});
        dirty.mark();
        if (!allowed) {
            answer_page(tabs[tab], site, "default");
            return;
        }
        notification_sites[site] = *allowed;
        tell_notification_sites();
        if (on_notification_sites_changed)
            on_notification_sites_changed();
        // Every tab that was asking the same has its answer.
        answer_page(tabs[tab], site, notification_state(site));
        for (Tab& other : tabs) {
            if (other.permission_ask == site) {
                other.permission_ask.clear();
                answer_page(other, site, notification_state(site));
            }
        }
    }

    // The reader changes their mind in the menu: a site allowed, blocked,
    // or — neither — forgotten, so that it may ask again. A site no longer
    // allowed has its notices taken down.
    void set_notification_site(std::string const& site, std::optional<bool> allowed)
    {
        if (allowed)
            notification_sites[site] = *allowed;
        else
            notification_sites.erase(site);
        tell_notification_sites();
        if (on_notification_sites_changed)
            on_notification_sites_changed();
        if (notifier && !(allowed && *allowed)) {
            for (auto const& [id, shown] : shown_notices) {
                if (shown.site == site)
                    notifier->close(id);
            }
        }
        dirty.mark();
    }

    // Each page's copy of what the reader has said, told again.
    void tell_notification_sites()
    {
        tell_pages([sites = notification_sites, available = notifications_available](Browser& page) {
            page.m_impl->notification_sites = sites;
            page.m_impl->notifications_available = available;
        });
    }

    void answer_page(Tab& tab, std::string const& site, std::string const& state)
    {
        if (engine_of(tab)) {
            ask(tab, [site, state](Browser& page) {
                if (!page.m_impl->tabs.empty())
                    page.m_impl->notification_answered(page.m_impl->tabs.front(), site, state);
            });
            return;
        }
        notification_answered(tab, site, state);
    }

    // The page's side of the answer: the document that asked hears it, if
    // it is still the one there.
    void notification_answered(Tab& tab, std::string const& site, std::string const& state)
    {
        HistoryEntry const* const entry = tab.current();
        if (!tab.realm || !entry || notification_site(entry->final_url) != site)
            return;
        tab.realm->notification_permission_answered(state);
        dirty.mark();
    }

    // A page shows a notification: named by the page, shown by the shell.
    std::uint64_t show_notice(dom::Document const* document, std::string const& site, bindings::NotificationRequest const& request)
    {
        if (notification_state(site) != "granted")
            return 0;
        std::uint64_t const id = ++notice_ids;
        if (engine_self) {
            ask_shell([id, site, request](Impl& shell, std::size_t tab) { shell.show_notice_for(tab, id, site, request); });
            return id;
        }
        Tab const* const owner = tab_of(document);
        if (!owner)
            return 0;
        show_notice_for(index_of(*owner), id, site, request);
        return id;
    }

    void show_notice_for(std::size_t tab, std::uint64_t page_id, std::string const& site, bindings::NotificationRequest const& request)
    {
        if (tab >= tabs.size())
            return;
        // The shell's own word on it: the site is allowed, and it is the
        // site this tab is on — a page speaks for no other.
        HistoryEntry const* const entry = tabs[tab].current();
        auto const allowed = notification_sites.find(site);
        if (!notifier || !entry || notification_site(entry->final_url) != site || allowed == notification_sites.end() || !allowed->second) {
            tell_page_of_notice(tabs[tab], page_id, "error");
            return;
        }
        // Its picture first, if it has one: fetched as the page's own would
        // be, on the loader's threads, and decoded there.
        if (!request.icon.empty()) {
            if (std::optional<net::Url> const icon = net::parse_url(request.icon)) {
                auto coming = std::make_shared<PictureComing>();
                net::Url const page_url = entry->final_url;
                auto const done = [coming, wake = wake_window](net::FetchResult const& result) {
                    std::shared_ptr<Bitmap const> picture;
                    if (result.response && result.response->status == 200 && result.response->body.size() <= max_icon_bytes)
                        picture = notice_picture(result.response->body);
                    {
                        std::lock_guard const lock(coming->mutex);
                        coming->picture = std::move(picture);
                        coming->done = true;
                    }
                    if (wake)
                        wake();
                };
                if (loader.fetch_in_background(*icon, page_url, referrer_for(&page_url, *icon), net::ResourceKind::Image, tabs[tab].container, done)) {
                    WaitingNotice waiting;
                    waiting.who = notice_owner(tabs[tab], page_id, site, request.tag);
                    waiting.request = request;
                    waiting.coming = std::move(coming);
                    waiting_notices.push_back(std::move(waiting));
                    return;
                }
            }
        }
        put_notice_up(tab, page_id, site, request, nullptr);
    }

    // A page's picture for a notice, at no more than the notifier's size.
    static std::shared_ptr<Bitmap const> notice_picture(std::vector<std::uint8_t> const& bytes)
    {
        std::optional<Bitmap> decoded = decode_image_bytes(bytes, platform::notice_picture_size);
        if (!decoded || decoded->width() <= 0 || decoded->height() <= 0)
            return nullptr;
        int const largest = std::max(decoded->width(), decoded->height());
        if (largest <= platform::notice_picture_size)
            return std::make_shared<Bitmap const>(std::move(*decoded));
        int const width = std::max(1, decoded->width() * platform::notice_picture_size / largest);
        int const height = std::max(1, decoded->height() * platform::notice_picture_size / largest);
        auto smaller = std::make_shared<Bitmap>(width, height, Color::rgba(0, 0, 0, 0));
        smaller->draw_scaled(*decoded, Rect { 0, 0, width, height });
        return smaller;
    }

    ShownNotice notice_owner(Tab const& tab, std::uint64_t page_id, std::string const& site, std::string const& tag) const
    {
        ShownNotice who;
        who.engine = tab.engine;
        who.document = tab.engine ? nullptr : tab.document.get();
        who.page_id = page_id;
        who.site = site;
        who.tag = tag;
        return who;
    }

    // The notices whose pictures have come (or failed) go up, if their tab
    // is still on their site; those whose tab is gone are dropped.
    bool show_waiting_notices()
    {
        bool shown = false;
        for (auto it = waiting_notices.begin(); it != waiting_notices.end();) {
            std::shared_ptr<Bitmap const> picture;
            {
                std::lock_guard const lock(it->coming->mutex);
                if (!it->coming->done) {
                    ++it;
                    continue;
                }
                picture = it->coming->picture;
            }
            WaitingNotice const waiting = std::move(*it);
            it = waiting_notices.erase(it);
            if (Tab* const tab = tab_of_notice(waiting.who)) {
                put_notice_up(index_of(*tab), waiting.who.page_id, waiting.who.site, waiting.request, std::move(picture));
                shown = true;
            }
        }
        return shown;
    }

    // The notice goes to the desktop: the shell's word on its site is
    // asked again, as the moments its picture took may have changed it.
    void put_notice_up(std::size_t tab, std::uint64_t page_id, std::string const& site, bindings::NotificationRequest const& request,
        std::shared_ptr<Bitmap const> picture)
    {
        HistoryEntry const* const entry = tab < tabs.size() ? tabs[tab].current() : nullptr;
        auto const allowed = notification_sites.find(site);
        if (!notifier || !entry || notification_site(entry->final_url) != site || allowed == notification_sites.end() || !allowed->second) {
            if (tab < tabs.size())
                tell_page_of_notice(tabs[tab], page_id, "error");
            return;
        }
        // One with the same tag, of the same site, gives way to it.
        std::uint64_t replaces = 0;
        if (!request.tag.empty()) {
            for (auto const& [id, shown] : shown_notices) {
                if (shown.site == site && shown.tag == request.tag)
                    replaces = id;
            }
        }
        platform::Notice notice;
        notice.title = request.title;
        notice.body = request.body;
        notice.site = site_shown(site);
        notice.stays = request.require_interaction;
        notice.silent = request.silent;
        notice.picture = std::move(picture);
        std::uint64_t const id = notifier->show(notice, replaces);
        if (replaces != 0) {
            ShownNotice const before = shown_notices[replaces];
            shown_notices.erase(replaces);
            if (Tab* const its = tab_of_notice(before))
                tell_page_of_notice(*its, before.page_id, "close");
        }
        shown_notices[id] = notice_owner(tabs[tab], page_id, site, request.tag);
    }

    Tab* tab_of_notice(ShownNotice const& shown)
    {
        std::shared_ptr<Engine> const engine = shown.engine.lock();
        for (Tab& tab : tabs) {
            if (engine ? tab.engine == engine : (!tab.engine && shown.document != nullptr && tab.document.get() == shown.document))
                return &tab;
        }
        return nullptr;
    }

    // What became of a notice, told to the page that made it; a press
    // comes with the desktop's leave for the window to come forward.
    void tell_page_of_notice(Tab& tab, std::uint64_t page_id, std::string const& type, std::string token = {})
    {
        if (engine_of(tab)) {
            ask(tab, [page_id, type, token](Browser& page) {
                if (!page.m_impl->tabs.empty())
                    page.m_impl->notice_event(page.m_impl->tabs.front(), page_id, type, token);
            });
            return;
        }
        notice_event(tab, page_id, type, token);
    }

    // The page hears; a press it did not cancel brings its tab to the front
    // and the window with it (the Notifications Standard's "activate", as
    // Firefox does it): the page's own `click` handler may keep the reader
    // where they are with preventDefault().
    void notice_event(Tab& tab, std::uint64_t page_id, std::string const& type, std::string const& token)
    {
        if (!tab.realm)
            return;
        bool const forward = tab.realm->notification_event(page_id, type) && type == "click";
        dirty.mark();
        if (!forward)
            return;
        if (engine_self)
            ask_shell([token](Impl& shell, std::size_t at) { shell.bring_forward(at, token); });
        else
            bring_forward(index_of(tab), token);
    }

    void bring_forward(std::size_t tab, std::string const& token)
    {
        if (tab >= tabs.size())
            return;
        if (&tabs[tab] != active_tab())
            select_tab(tab);
        if (raise_window)
            raise_window(token);
        dirty.mark();
    }

    // A page takes its notification down.
    void close_notice(dom::Document const* document, std::uint64_t page_id)
    {
        if (engine_self) {
            ask_shell([page_id](Impl& shell, std::size_t tab) { shell.close_notice_for(tab, page_id); });
            return;
        }
        if (Tab const* const owner = tab_of(document))
            close_notice_for(index_of(*owner), page_id);
    }

    void close_notice_for(std::size_t tab, std::uint64_t page_id)
    {
        if (tab >= tabs.size() || !notifier)
            return;
        // Not up yet, its picture still coming: it never goes up.
        for (auto it = waiting_notices.begin(); it != waiting_notices.end(); ++it) {
            if (it->who.page_id == page_id && tab_of_notice(it->who) == &tabs[tab]) {
                waiting_notices.erase(it);
                tell_page_of_notice(tabs[tab], page_id, "close");
                return;
            }
        }
        for (auto const& [id, shown] : shown_notices) {
            if (shown.page_id == page_id && tab_of_notice(shown) == &tabs[tab]) {
                notifier->close(id);
                return;
            }
        }
    }

    // The shell hears the notifier: whether it is there, and what became
    // of the notices; and tidies the questions and notices of tabs that
    // have moved on. True when something was heard.
    bool hear_notifier()
    {
        if (engine_self)
            return false;
        bool heard = false;
        bool const available = notifier != nullptr && notifier->available();
        if (available != notifications_available) {
            notifications_available = available;
            tell_notification_sites();
            heard = true;
        }
        for (Tab& tab : tabs) {
            if (!tab.permission_ask.empty() && !notification_question(tab)) {
                tab.permission_ask.clear();
                dirty.mark();
            }
        }
        if (!notifier)
            return heard;
        heard = show_waiting_notices() || heard;
        for (platform::Notifier::Event const& event : notifier->take_events()) {
            auto const found = shown_notices.find(event.id);
            if (found == shown_notices.end())
                continue;
            heard = true;
            ShownNotice const shown = found->second;
            char const* type = "show";
            switch (event.kind) {
            case platform::Notifier::Event::Kind::Shown: type = "show"; break;
            case platform::Notifier::Event::Kind::Clicked: type = "click"; break;
            case platform::Notifier::Event::Kind::Closed: type = "close"; break;
            case platform::Notifier::Event::Kind::Failed: type = "error"; break;
            }
            if (event.kind == platform::Notifier::Event::Kind::Closed || event.kind == platform::Notifier::Event::Kind::Failed)
                shown_notices.erase(found);
            Tab* const tab = tab_of_notice(shown);
            if (!tab)
                continue;
            // Pressed: its page hears first, and then — unless it said no —
            // its tab and the window come forward.
            tell_page_of_notice(*tab, shown.page_id, type, event.activation_token);
        }
        // A notice whose tab is gone has no one to tell: it is taken down.
        for (auto it = shown_notices.begin(); it != shown_notices.end();) {
            if (tab_of_notice(it->second) == nullptr) {
                notifier->close(it->first);
                it = shown_notices.erase(it);
            } else {
                ++it;
            }
        }
        return heard;
    }

    // --- Chrome geometry -------------------------------------------------------

    ChromeLayout layout_chrome() const
    {
        if (page_fullscreen()) {
            // A page's element is shown full screen: the page has the whole
            // window, and nothing of the shell's is drawn or hit.
            ChromeLayout whole;
            whole.content = Rect { 0, 0, width, height };
            return whole;
        }
        Theme const& t = theme;
        ChromeLayout c;
        // An engine's frame is its page's: none of the chrome is laid out in
        // it, only what is drawn over a page and is the page's own — the
        // developer tools under it, the words at its foot, its menus.
        bool const page_only = engine_self != nullptr;
        int content_top = 0;
        if (!page_only) {
            c.tab_strip = Rect { 0, 0, width, t.tab_strip_height };
            c.toolbar = Rect { 0, t.tab_strip_height, width, t.toolbar_height };
            content_top = t.tab_strip_height + t.toolbar_height;
        }
        if (!page_only && bookmarks_bar_shown()) {
            // The bar is the toolbar's second row, and takes its height from the content.
            c.bookmarks_bar = Rect { 0, content_top, width, t.bookmarks_bar_height };
            content_top += t.bookmarks_bar_height;
        }
        if (Tab const* const front = page_only ? nullptr : active_tab(); front && notification_question(*front)) {
            // A page's question, under the toolbar and over the find bar:
            // what is asked at the left, the answers at the right.
            c.permission_bar = Rect { 0, content_top, width, t.find_height };
            int const button_height = t.address_height;
            int const button_y = content_top + (t.find_height - button_height) / 2;
            auto const button_width = [&](std::string_view label) {
                return static_cast<int>(text_width(decode_utf8(std::string(label)), t.font_size) + 0.5f) + 4 * t.padding;
            };
            int right = width - t.padding;
            c.permission_close = Rect { right - button_height, button_y, button_height, button_height };
            right = c.permission_close.x - t.padding;
            c.permission_block = Rect { right - button_width("Block"), button_y, button_width("Block"), button_height };
            right = c.permission_block.x - t.padding;
            c.permission_allow = Rect { right - button_width("Allow"), button_y, button_width("Allow"), button_height };
            content_top += t.find_height;
        }
        if (!page_only && find_open) {
            // The find bar sits under the toolbar and takes its height from the content.
            c.find_bar = Rect { 0, content_top, width, t.find_height };
            int const box_width = std::min(std::clamp(width / 2, 120, 360), std::max(0, width - 2 * t.padding));
            c.find_box = Rect { t.padding, content_top + (t.find_height - t.address_height) / 2,
                box_width, t.address_height };
            content_top += t.find_height;
        }
        // The page has the window down to its foot. What the shell has to
        // say — where a link leads, what is loading, a notice — floats over
        // the page's bottom corner while there is something to say, and is
        // not there otherwise: no bar is kept for it.
        c.content = Rect { 0, content_top, width, std::max(0, height - content_top) };
        if (devtools_open && !pages_in_engines) {
            // The panel takes the bottom of the content: the tree left, the
            // inspected element's box and style right.
            int const panel = std::min(t.devtools_height, c.content.height / 2);
            c.devtools = Rect { 0, c.content.bottom() - panel, width, panel };
            c.content.height -= panel;
            int const tree_width = width * 55 / 100;
            c.devtools_tree = Rect { 0, c.devtools.y + t.border_width, tree_width, panel - t.border_width };
            c.devtools_styles = Rect { tree_width + t.padding, c.devtools.y + t.border_width + t.padding / 2,
                std::max(0, width - tree_width - 2 * t.padding), panel - t.border_width };
        }
        // (Where the pages are in engines, the words at a page's foot are
        // its engine's to say, in the page's picture.)
        if (std::string const said = pages_in_engines ? std::string() : status_text(); status_worth_showing(said)) {
            // As wide as its words, up to three fifths of the window.
            int const wanted = static_cast<int>(text_width(decode_utf8(said), t.status_font_size) + 0.5f) + 2 * t.padding;
            int const box_width = std::min(wanted, std::max(0, width * 3 / 5));
            c.status = Rect { 0, c.content.bottom() - t.status_height, box_width, t.status_height };
        }
        if (palette_open) {
            // The palette floats over the top of the content, centred: the
            // query box, then the commands shown, a row of text each; with
            // nothing matching, one row's room for saying so.
            int const box_width = std::min(std::max(240, width * 3 / 5), std::max(0, width - 4 * t.padding));
            int const row_height = static_cast<int>(t.font_size * 2);
            std::size_t const shown = std::min(palette_matches.size(), palette_rows_shown);
            int const rows_height = static_cast<int>(std::max<std::size_t>(shown, 1)) * row_height;
            int const palette_height = std::min(c.content.height - 2 * t.padding,
                3 * t.padding + t.address_height + rows_height + t.padding);
            c.palette = Rect { (width - box_width) / 2, c.content.y + 2 * t.padding, box_width, std::max(0, palette_height) };
            c.palette_box = Rect { c.palette.x + t.padding, c.palette.y + t.padding, box_width - 2 * t.padding, t.address_height };
            int const rows_top = c.palette_box.bottom() + t.padding;
            for (std::size_t i = 0; i < shown; ++i) {
                Rect const row { c.palette.x + t.padding, rows_top + static_cast<int>(i) * row_height,
                    box_width - 2 * t.padding, row_height };
                if (row.bottom() > c.palette.bottom() - t.padding)
                    break;
                c.palette_rows.push_back(row);
            }
        }
        if (page_only) {
            c.menus.reserve(menus.size());
            for (std::size_t i = 0; i < menus.size(); ++i)
                c.menus.push_back(lay_out_menu(menus[i], i > 0 ? &c.menus[i - 1] : nullptr));
            return c;
        }

        // The window's controls, when the shell draws the frame: three
        // buttons at the strip's right end, which the tabs make room for.
        int reserved = 0;
        c.window_controls = window_controls;
        if (window_controls) {
            int const button_y = (t.tab_strip_height - t.button_size) / 2;
            c.close_button = Rect { width - t.padding - t.button_size, button_y, t.button_size, t.button_size };
            c.maximize_button = Rect { c.close_button.x - t.padding - t.button_size, button_y, t.button_size, t.button_size };
            c.minimize_button = Rect { c.maximize_button.x - t.padding - t.button_size, button_y, t.button_size, t.button_size };
            reserved = 3 * (t.button_size + t.padding);
        }
        int const count = static_cast<int>(tabs.size());
        // A pinned tab is its icon and the room about it, no more; the
        // others share what the pinned ones leave.
        int const pinned = static_cast<int>(pinned_count());
        int const pinned_width = t.tab_icon_size + 2 * (t.padding + 2);
        int const shared = count - pinned;
        int const available = width - 3 * t.padding - t.button_size - reserved - pinned * (pinned_width + t.tab_gap);
        int tab_width = shared > 0 ? (available - (shared - 1) * t.tab_gap) / shared : t.tab_max_width;
        tab_width = std::clamp(tab_width, t.tab_min_width, t.tab_max_width);
        // Attached, a tab stands on the toolbar; floating, it sits in the
        // middle of the strip with the strip showing above and below it.
        int const tab_y = t.tab_shape == TabShape::Floating ? (t.tab_strip_height - t.tab_height) / 2
                                                            : t.tab_strip_height - t.tab_height;
        int const close_size = std::max(10, t.tab_height - 12);
        int x = t.padding;
        for (int i = 0; i < count; ++i) {
            int const this_width = i < pinned ? pinned_width : tab_width;
            Rect const tab { x, tab_y, this_width, t.tab_height };
            c.tabs.push_back(tab);
            // A pinned tab has no close button: an empty rect, which nothing hits.
            c.tab_close_buttons.push_back(i < pinned ? Rect {}
                                                     : Rect { tab.right() - t.padding - close_size,
                                                           tab.y + (tab.height - close_size) / 2, close_size, close_size });
            x += this_width + t.tab_gap;
        }
        int const new_tab_x = std::min(x + t.padding / 2, width - t.padding - t.button_size - reserved);
        c.new_tab_button = Rect { new_tab_x, tab_y + (t.tab_height - t.button_size) / 2,
            t.button_size, t.button_size };

        int const button_y = c.toolbar.y + (t.toolbar_height - t.button_size) / 2;
        int const step = t.button_size + t.padding;
        c.back_button = Rect { t.padding, button_y, t.button_size, t.button_size };
        c.forward_button = Rect { t.padding + step, button_y, t.button_size, t.button_size };
        c.reload_button = Rect { t.padding + 2 * step, button_y, t.button_size, t.button_size };
        int const address_x = c.reload_button.right() + 2 * t.padding;
        // The main menu's button sits at the toolbar's right end, the
        // reader button before it; the address bar takes what lies between.
        c.menu_button = Rect { std::max(address_x, width - t.padding - t.button_size), button_y,
            t.button_size, t.button_size };
        c.reader_button = Rect { std::max(address_x, c.menu_button.x - step), button_y,
            t.button_size, t.button_size };
        c.star_button = Rect { std::max(address_x, c.reader_button.x - step), button_y, t.button_size, t.button_size };
        c.address = Rect { address_x, c.toolbar.y + (t.toolbar_height - t.address_height) / 2,
            std::max(0, c.star_button.x - 2 * t.padding - address_x), t.address_height };

        // The bar's bookmarks, left to right while they fit. Every one but
        // the last leaves room for the chevrons, which stand at the bar's
        // right end when any did not fit and open the rest as a menu.
        if (!c.bookmarks_bar.is_empty()) {
            std::vector<int> const& widths = bookmark_widths();
            std::vector<BookmarkNode> const& on_bar = bookmarks.bar().children;
            int const item_height = std::max(1, t.bookmarks_bar_height - t.padding);
            int const item_y = c.bookmarks_bar.y + (t.bookmarks_bar_height - item_height) / 2;
            int bar_x = t.padding;
            for (std::size_t i = 0; i < on_bar.size() && i < widths.size(); ++i) {
                bool const last = i + 1 == on_bar.size();
                int const limit = width - t.padding - (last ? 0 : t.button_size + t.padding);
                if (bar_x + widths[i] > limit)
                    break;
                c.bookmark_items.push_back(Rect { bar_x, item_y, widths[i], item_height });
                c.bookmark_ids.push_back(on_bar[i].id);
                bar_x += widths[i] + t.padding / 2;
            }
            if (c.bookmark_items.size() < on_bar.size())
                c.bookmarks_overflow = Rect { width - t.padding - t.button_size, item_y, t.button_size, item_height };
        }

        // The open menus, over everything: each submenu placed by the menu
        // it opened from.
        c.menus.reserve(menus.size());
        for (std::size_t i = 0; i < menus.size(); ++i)
            c.menus.push_back(lay_out_menu(menus[i], i > 0 ? &c.menus[i - 1] : nullptr));
        return c;
    }

    int max_scroll(Tab const& tab) const
    {
        ChromeLayout const c = layout_chrome();
        int const page_height = static_cast<int>(tab.layout.page_height + 0.5f);
        return std::max(0, page_height - c.content.height);
    }

    void set_scroll(Tab& tab, int y)
    {
        int const clamped = std::clamp(y, 0, max_scroll(tab));
        if (clamped == tab.scroll_y)
            return;
        tab.scroll_y = clamped;
        if (HistoryEntry* const entry = tab.current())
            entry->scroll_y = clamped;
        settle_scrolls(tab);
        // The page moved under the view: what it shows is painted from the
        // bands kept, which see for themselves any box that moved with it.
        dirty.scrolled();
        if (tab.realm)
            tab.realm->scrolled(nullptr);
    }


    // Puts the reader's scrolling on the fragments — each box's own, then
    // the page's, then whatever sticks — so that everything reading the
    // tree, the painter included, sees the coordinates the content is
    // drawn at. After every change to any of them.
    void settle_scrolls(Tab& tab)
    {
        ChromeLayout const c = layout_chrome();
        layout::apply_scroll(tab.layout.root, tab.scrolls, tab.applied);
        layout::apply_page_scroll(tab.layout, static_cast<float>(std::max(1, c.content.width)),
            static_cast<float>(std::max(1, c.content.height)),
            layout::ScrollOffset { 0, static_cast<float>(tab.scroll_y) }, tab.applied_page,
            &tab.applied);
    }

    // --- Boxes that scroll ---------------------------------------------------------

    // The scrollport of a box that scrolls: its padding box, where its
    // content shows and where its bars are drawn.
    static bool in_scrollport(layout::Fragment const& box, float px, float py)
    {
        css::ComputedStyle const& s = *box.style;
        float const left = box.x + s.border_left.width;
        float const top = box.y + s.border_top.width;
        float const right = box.x + box.width - s.border_right.width;
        float const bottom = box.y + box.height - s.border_bottom.width;
        return px >= left && px < right && py >= top && py < bottom;
    }

    // A box a reader can move by hand: `hidden` clips and can be scrolled
    // by a script, but gives a reader no way in at all.
    static bool reader_can_scroll(layout::Fragment const& box)
    {
        if (!layout::is_scroll_container(box) || !box.element)
            return false;
        css::ComputedStyle const& s = *box.style;
        return s.overflow_x != css::Overflow::Hidden || s.overflow_y != css::Overflow::Hidden;
    }

    // How a box takes one push of the wheel: down the page when it has room
    // there, across it when that is the only way it can move — a wide table
    // or a strip of cards under a plain wheel, which is what a reader gets
    // everywhere else. Absent when the box has no room either way, and the
    // push then belongs to the box around it.
    static std::optional<layout::ScrollOffset> wheel_delta(
        layout::Fragment const& box, float delta, layout::ScrollOffsets const& at)
    {
        layout::ScrollOffset const now = layout::scroll_of(box, &at);
        if ((delta > 0 && now.y < box.scroll_range_y) || (delta < 0 && now.y > 0))
            return layout::ScrollOffset { 0, delta };
        if ((delta > 0 && now.x < box.scroll_range_x) || (delta < 0 && now.x > 0))
            return layout::ScrollOffset { delta, 0 };
        return std::nullopt;
    }

    // The box a wheel over this page point should move: the innermost one
    // whose scrollport holds the point and that has room left to take it. A
    // box with none passes the notch on to the box around it, and the page
    // answers when none of them can — the chaining every browser does.
    static layout::Fragment const* scroller_at(
        layout::Fragment const& box, float px, float py, float delta, layout::ScrollOffsets const& at)
    {
        bool const clips = layout::is_scroll_container(box);
        if (clips && !in_scrollport(box, px, py))
            return nullptr; // what is inside it is out of sight here
        for (layout::Fragment const& child : box.children) {
            if (layout::Fragment const* const found = scroller_at(child, px, py, delta, at))
                return found;
        }
        if (!clips || !reader_can_scroll(box))
            return nullptr;
        return wheel_delta(box, delta, at) ? &box : nullptr;
    }

    // Moves one box's content, and the fragments with it. False when the
    // box had no room to move that way, so the reader's push passes on.
    bool scroll_box_to(Tab& tab, layout::Fragment const& box, layout::ScrollOffset want)
    {
        if (!box.element)
            return false;
        want.x = std::clamp(want.x, 0.0f, box.scroll_range_x);
        want.y = std::clamp(want.y, 0.0f, box.scroll_range_y);
        layout::ScrollOffset& at = tab.scrolls[box.element];
        if (want.x == at.x && want.y == at.y)
            return false;
        at = want;
        settle_scrolls(tab);
        dirty.mark();
        if (tab.realm)
            tab.realm->scrolled(box.element);
        return true;
    }

    bool scroll_box_by(Tab& tab, layout::Fragment const& box, float dx, float dy)
    {
        layout::ScrollOffset const at = layout::scroll_of(box, &tab.scrolls);
        return scroll_box_to(tab, box, layout::ScrollOffset { at.x + dx, at.y + dy });
    }

    // The box the keyboard moves, when it is still on the page and still
    // has somewhere to go.
    layout::Fragment const* keyboard_scroller(Tab const& tab) const
    {
        if (!tab.scroller)
            return nullptr;
        layout::Fragment const* const box = fragment_for(tab.layout.root, tab.scroller);
        if (!box || (box->scroll_range_x <= 0 && box->scroll_range_y <= 0))
            return nullptr;
        return box;
    }

    // The innermost box that scrolls whose scrollport holds a page point,
    // whether or not it has room left to move.
    static layout::Fragment const* scrollport_at(layout::Fragment const& box, float px, float py)
    {
        bool const clips = layout::is_scroll_container(box);
        if (clips && !in_scrollport(box, px, py))
            return nullptr;
        for (layout::Fragment const& child : box.children) {
            if (layout::Fragment const* const found = scrollport_at(child, px, py))
                return found;
        }
        return clips ? &box : nullptr;
    }

    // The boxes that scroll between a rectangle of the page and the root,
    // outermost first: what has to move for that rectangle to be in sight.
    // `found` is set when the walk reached the fragment asked for.
    static bool scroll_chain(layout::Fragment const& box, layout::Fragment const* target,
        layout::TextRun const* run, std::vector<layout::Fragment const*>& chain)
    {
        if (&box == target)
            return true;
        for (layout::TextRun const& own : box.runs) {
            if (&own == run)
                return true;
        }
        bool const clips = layout::is_scroll_container(box);
        if (clips)
            chain.push_back(&box);
        for (layout::Fragment const& child : box.children) {
            if (scroll_chain(child, target, run, chain))
                return true;
        }
        if (clips)
            chain.pop_back();
        return false;
    }

    // Moves every box that scrolls around a rectangle of the page until the
    // rectangle is inside each of their scrollports, outermost first — an
    // inner box travels with the outer one, so its own numbers are only
    // settled once the outer one has stopped. What the page itself has to
    // do is left to the caller: the rectangle's coordinates are live and
    // have moved by the time this returns.
    void reveal_within_boxes(Tab& tab, std::vector<layout::Fragment const*> const& chain,
        std::function<Rect()> const& where)
    {
        for (layout::Fragment const* box : chain) {
            css::ComputedStyle const& s = *box->style;
            Rect const target = where();
            float const port_left = box->x + s.border_left.width;
            float const port_top = box->y + s.border_top.width;
            float const port_right = box->x + box->width - s.border_right.width;
            float const port_bottom = box->y + box->height - s.border_bottom.width;
            // A target too big for the scrollport is shown from its start
            // edge: seeing its end and nothing else is no use to a reader.
            float dx = 0;
            if (static_cast<float>(target.x) < port_left
                || static_cast<float>(target.width) > port_right - port_left)
                dx = static_cast<float>(target.x) - port_left;
            else if (static_cast<float>(target.right()) > port_right)
                dx = static_cast<float>(target.right()) - port_right;
            float dy = 0;
            if (static_cast<float>(target.y) < port_top
                || static_cast<float>(target.height) > port_bottom - port_top)
                dy = static_cast<float>(target.y) - port_top;
            else if (static_cast<float>(target.bottom()) > port_bottom)
                dy = static_cast<float>(target.bottom()) - port_bottom;
            if (dx != 0 || dy != 0)
                scroll_box_by(tab, *box, dx, dy);
        }
    }

    // A scrollbar under a page point: which box's, which axis, and whether
    // the pointer took hold of the thumb or of the track beside it.
    struct BarHit {
        layout::Fragment const* box = nullptr;
        bool vertical = true;
        bool on_thumb = false;
        float grab = 0; // how far into the thumb the pointer took hold
    };

    static std::optional<BarHit> bar_at(layout::Fragment const& box, float px, float py,
        layout::ScrollOffsets const& at)
    {
        bool const clips = layout::is_scroll_container(box);
        if (clips && !in_scrollport(box, px, py))
            return std::nullopt;
        for (layout::Fragment const& child : box.children) {
            if (std::optional<BarHit> const found = bar_at(child, px, py, at))
                return found;
        }
        if (!clips || !reader_can_scroll(box))
            return std::nullopt;
        layout::ScrollOffset const offset = layout::scroll_of(box, &at);
        int const x = static_cast<int>(px);
        int const y = static_cast<int>(py);
        if (std::optional<paint::ScrollbarGeometry> const bar
            = paint::vertical_scrollbar(box, offset)) {
            if (bar->track.contains(x, y)) {
                return BarHit { &box, true, bar->thumb.contains(x, y),
                    py - static_cast<float>(bar->thumb.y) };
            }
        }
        if (std::optional<paint::ScrollbarGeometry> const bar
            = paint::horizontal_scrollbar(box, offset)) {
            if (bar->track.contains(x, y)) {
                return BarHit { &box, false, bar->thumb.contains(x, y),
                    px - static_cast<float>(bar->thumb.x) };
            }
        }
        return std::nullopt;
    }

    // The pointer has the thumb: where along the track it now stands is
    // where the content stands along its own range.
    void drag_bar_to(Tab& tab, layout::Fragment const& box, bool vertical, float grab, float px,
        float py)
    {
        layout::ScrollOffset const at = layout::scroll_of(box, &tab.scrolls);
        std::optional<paint::ScrollbarGeometry> const bar
            = vertical ? paint::vertical_scrollbar(box, at) : paint::horizontal_scrollbar(box, at);
        if (!bar)
            return;
        float const track_start
            = static_cast<float>(vertical ? bar->track.y : bar->track.x);
        float const travel = static_cast<float>(vertical ? bar->track.height - bar->thumb.height
                                                         : bar->track.width - bar->thumb.width);
        if (travel <= 0)
            return;
        float const range = vertical ? box.scroll_range_y : box.scroll_range_x;
        float const along = std::clamp(((vertical ? py : px) - grab - track_start) / travel, 0.0f, 1.0f);
        layout::ScrollOffset want = at;
        (vertical ? want.y : want.x) = along * range;
        scroll_box_to(tab, box, want);
    }

    // A click beside the thumb moves by a scrollport at a time, the way it
    // does everywhere: towards the pointer.
    void page_bar(Tab& tab, BarHit const& hit)
    {
        layout::Fragment const& box = *hit.box;
        css::ComputedStyle const& s = *box.style;
        float const port = hit.vertical
            ? box.height - s.border_top.width - s.border_bottom.width
            : box.width - s.border_left.width - s.border_right.width;
        float const step = hit.grab < 0 ? -port : port;
        scroll_box_by(tab, box, hit.vertical ? 0.0f : step, hit.vertical ? step : 0.0f);
    }

    // --- Rendering a history entry ------------------------------------------------

    // What media queries see: the content area.
    css::MediaContext media_context()
    {
        ChromeLayout const c = layout_chrome();
        return css::MediaContext { static_cast<float>(std::max(1, c.content.width)),
            static_cast<float>(std::max(1, c.content.height)), scale };
    }

    // Device px to the CSS px a page's script sees, and back.
    float to_css_px(float device_px) const { return device_px / scale; }
    int to_device_px(double css_px) const { return static_cast<int>(std::lround(css_px * static_cast<double>(scale))); }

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
    static void note_paint_changes(Tab& tab, css::RestyleOutcome const& outcome)
    {
        if (outcome.whole || tab.paint_stamps.size() > 200000) {
            tab.paint_stamps.clear();
            ++tab.paint_epoch;
            return;
        }
        for (dom::Element const* element : outcome.changed) {
            tab.paint_stamps[element] = ++tab.paint_clock;
            if (tab.plane_elements.contains(element))
                ++tab.plane_stamps;
        }
    }

    std::optional<css::RestyleOutcome> restyle(Tab& tab, bool for_the_viewport = false)
    {
        if (!tab.document)
            return std::nullopt;
        text::FontManager::instance().set_page_fonts(tab.fonts);
        css::MediaContext const media = media_context();
        bool const width_changed = tab.style_media.width != media.width;
        bool const height_changed = tab.style_media.height != media.height;
        bool const same_viewport = !width_changed && !height_changed
            && tab.style_media.device_scale == media.device_scale;
        bool compiled = false;
        if (!tab.style_set || (!same_viewport && !tab.style_set->same_rules_for(media))) {
            Stopwatch const compiling(profile.sheets_ms);
            Stopwatch const compile_part(profile.style_compile_ms);
            std::optional<net::Url> const base = tab.index < tab.history.size()
                ? std::optional<net::Url>(base_of(tab, tab.history[tab.index]))
                : std::nullopt;
            tab.style_set.emplace(tab.sheets, media, base ? &*base : nullptr);
            if (net::ContentSecurityPolicy* const policy = tab.policy.get()) {
                tab.style_set->set_style_attribute_check([policy](dom::Element const&, std::string_view text) {
                    return !policy->inline_refusal(net::InlineKind::StyleAttribute, {}, text);
                });
            }
            compiled = true;
        } else if (!same_viewport) {
            tab.style_set->set_viewport(media.width, media.height);
        }
        tab.style_media = media;
        // The same rules, and nothing in them measured against the side of
        // the viewport that changed: the styles are what they were.
        bool const touched = (width_changed && tab.style_set->viewport_width_lengths())
            || (height_changed && tab.style_set->viewport_height_lengths());
        if (for_the_viewport && !compiled && !tab.styles.empty() && !touched)
            return std::nullopt;
        std::optional<css::RestyleOutcome> outcome;
        {
            // Only what changed since the last restyle is computed again,
            // unless nothing bounds the change; layout stays whole.
            Stopwatch const resolving(profile.restyle_ms);
            auto const restyle_started = std::chrono::steady_clock::now();
            tab.styled_states = tab.document->state_version();
            outcome = css::update_styles(*tab.document, *tab.style_set, tab.styles, tab.style_record);
            note_paint_changes(tab, *outcome);
            profile.restyled_elements += outcome->computed;
            profile.whole_restyles += outcome->whole ? 1 : 0;
            // What the restyle may have moved no longer stands in the boxes
            // kept for the next layout.
            if (outcome->whole || outcome->boxes_reset) {
                tab.layout_cache->clear();
            } else {
                tab.layout_cache->drop(outcome->moved_elements);
                tab.layout_cache->drop(outcome->repainted);
            }
            // SASHFOLD_TRACE_FRAMES: why a restyle computed the whole
            // document, when it did.
            static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
            if (traced && outcome->whole)
                std::cerr << "restyle: " + trace_stamp() + "whole, " + std::to_string(outcome->computed) + " elements: " + std::string(outcome->reason) + "\n";
            else if (traced)
                std::cerr << "restyle: " + trace_stamp() + std::to_string(outcome->computed) + " elements in "
                        + std::to_string(static_cast<long>(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - restyle_started).count()))
                        + " ms (has " + std::to_string(static_cast<long>(css::has_turned_ms())) + " ms so far)\n";
        }
        ++profile.restyles;
        return outcome;
    }

    // Fetches for a tab's frames through the loader, with the page as first
    // party: a frame's document, an object's or an embed's whatever its
    // status, which goes with it, as a tab shows a server's error page, and
    // anything else only when it arrived.
    FrameFetcher frame_fetcher(Tab& tab)
    {
        HistoryEntry const* const entry = tab.current();
        net::Url const page_url = entry ? entry->final_url : net::Url {};
        std::string const container = tab.container;
        auto const frame_pdfs = entry ? entry->frame_pdfs : nullptr;
        return [this, page_url, container, frame_pdfs](net::Url const& url, net::Url const& from, net::ResourceKind kind,
                   net::RequestGuard const& guard) -> std::optional<FrameResponse> {
            net::FetchResult result
                = loader.load_subresource(url, page_url, referrer_for(&from, url), kind, guard, container);
            bool const document = kind == net::ResourceKind::Subdocument || kind == net::ResourceKind::Object;
            if (!result.response || (!document && result.response->status != 200))
                return std::nullopt;
            std::string const* const type = net::find_header(result.response->headers, "content-type");
            if (document && frame_pdfs && result.response->status == 200
                && is_pdf_response(type ? *type : std::string(), result.response->body)) {
                // A PDF in a frame, an embed or an object opens in the
                // viewer there, as in every browser, the page it is in
                // allowed to ask for it. The response's framing rules still
                // stand (frame-ancestors, X-Frame-Options); its other
                // policies are the site's, not the viewer's.
                std::string const* const disposition = net::find_header(result.response->headers, "content-disposition");
                std::shared_ptr<PdfHandle> const pdf = open_pdf(std::move(result.response->body), result.response->final_url,
                    download_file_name(disposition, result.response->final_url), page_url);
                frame_pdfs->push_back(pdf);
                std::string const viewer = pdf_viewer_page(*pdf);
                std::vector<net::Header> headers;
                for (net::Header const& header : result.response->headers) {
                    bool const policy = ascii_ci_equals(header.name, "content-security-policy");
                    if (!policy && !ascii_ci_equals(header.name, "content-security-policy-report-only")) {
                        headers.push_back(header);
                        continue;
                    }
                    if (!policy)
                        continue;
                    // Only the frame-ancestors directive of an enforced policy.
                    std::size_t start = 0;
                    while (start <= header.value.size()) {
                        std::size_t const end = std::min(header.value.find(';', start), header.value.size());
                        std::string const directive = trim(header.value.substr(start, end - start));
                        if (starts_with_ci(directive, "frame-ancestors"))
                            headers.push_back(net::Header { header.name, directive });
                        start = end + 1;
                    }
                }
                return FrameResponse { std::vector<std::uint8_t>(viewer.begin(), viewer.end()), "text/html; charset=utf-8",
                    result.response->final_url, std::move(headers), 200 };
            }
            return FrameResponse { std::move(result.response->body), type ? *type : "", result.response->final_url,
                std::move(result.response->headers), result.response->status };
        };
    }

    void relayout(Tab& tab)
    {
        if (!tab.document)
            return;
        // What changed since the last restyle without a script — the focus,
        // the pointer, a control's checkedness or value — is styled first:
        // the selectors read those states. Nothing marked costs a walk.
        if (tab.style_set && tab.document->state_version() != tab.styled_states)
            restyle(tab);
        // The page's own fonts answer this tab's families; another tab may
        // have set its own since.
        text::FontManager::instance().set_page_fonts(tab.fonts);
        ChromeLayout const c = layout_chrome();
        if (tab.laid_out_scale != scale)
            tab.layout_cache->clear();
        // A picture that came, went or changed since the last layout: its
        // element's box, and the boxes around it, are laid out afresh.
        {
            std::vector<dom::Element const*> pictured;
            for (auto const& [element, image] : tab.images) {
                auto const had = tab.laid_pictures.find(element);
                if (had == tab.laid_pictures.end() || had->second != image.bitmap.get())
                    pictured.push_back(element);
            }
            // (One whose picture went is not walked: it may be gone from the
            // document, freed, and its leaving marked the boxes around it.)
            if (pictured.size() > 256)
                tab.layout_cache->clear();
            else
                tab.layout_cache->drop(pictured);
            tab.laid_pictures.clear();
            for (auto const& [element, image] : tab.images)
                tab.laid_pictures.emplace(element, image.bitmap.get());
        }
        tab.laid_out_width = c.content.width;
        tab.laid_out_height = c.content.height;
        tab.laid_out_scale = scale;
        layout::EmbeddedStates const embedded = tab.realm ? bindings::embedded_states(*tab.realm) : layout::EmbeddedStates {};
        static bool const relayout_traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_REFRESH"); return asked && *asked == '1'; }();
        auto relayout_mark = std::chrono::steady_clock::now();
        std::string relayout_line;
        auto const relayout_lap = [&](char const* what) {
            if (!relayout_traced)
                return;
            auto const now = std::chrono::steady_clock::now();
            char part[64];
            std::snprintf(part, sizeof part, " %s %.2f", what, std::chrono::duration<double, std::milli>(now - relayout_mark).count());
            relayout_line += part;
            relayout_mark = now;
        };
        relayout_lap("before");
        {
            Stopwatch const laying_out(profile.relayout_ms);
            tab.layout = layout::layout_document(*tab.document, tab.styles,
                static_cast<float>(std::max(1, c.content.width)), &tab.images, &tab.controls,
                static_cast<float>(std::max(1, c.content.height)), scale, tab.realm ? &embedded : nullptr, &tab.backgrounds,
                tab.layout_cache.get());
            // Container queries answered against the boxes the layout made:
            // the containers whose boxes changed are restyled, with what is
            // in them, and the page laid out again.
            layout::settle_containers(*tab.style_set, tab.layout, [&] {
                css::RestyleOutcome const outcome = css::update_styles(*tab.document, *tab.style_set, tab.styles, tab.style_record);
                note_paint_changes(tab, outcome);
                profile.restyled_elements += outcome.computed;
                if (outcome.whole || outcome.boxes_reset)
                    tab.layout_cache->clear();
                else
                    tab.layout_cache->drop(outcome.moved_elements);
                tab.layout = layout::layout_document(*tab.document, tab.styles,
                    static_cast<float>(std::max(1, c.content.width)), &tab.images, &tab.controls,
                    static_cast<float>(std::max(1, c.content.height)), scale, tab.realm ? &embedded : nullptr, &tab.backgrounds,
                    tab.layout_cache.get());
            });
        }
        ++profile.relayouts;
        relayout_lap("layout");
        // The frames' documents, drawn into the layout; a frame drawn before
        // at the same size is taken as it was — but the frame whose document
        // holds the focused control is drawn again, and so is the one that
        // held it, since the caret and what was typed are in the picture.
        // Their documents set fonts of their own, so the page's are put back.
        if (HistoryEntry const* const entry = tab.current()) {
            dom::Element const* const focus_frame
                = tab.controls.focused ? frame_holding_in(tab.frames, tab.controls.focused->document()) : nullptr;
            for (dom::Element const* const container : { tab.focus_frame, focus_frame }) {
                if (container)
                    mark_stale(tab.frames, container);
            }
            tab.focus_frame = focus_frame;
            {
                Stopwatch const drawing(profile.frames_ms);
                draw_frames(entry->final_url, tab.layout, frame_fetcher(tab), scale, tab.policy.get(), &tab.frames, tab.realm.get(),
                    &tab.controls);
            }
            tab.closed_views.clear();
            text::FontManager::instance().set_page_fonts(tab.fonts);
        }
        relayout_lap("frames");
        tab.scroll_y = std::clamp(tab.scroll_y, 0, max_scroll(tab));
        // A page laid out again is at every scrollport's origin: what the
        // reader had moved is put back on, held inside whatever the new
        // shape can reach. Before the runs are gathered, so the selection
        // and find-in-page read the coordinates the content is drawn at.
        tab.applied.clear();
        tab.applied_page = {};
        settle_scrolls(tab);
        // The selection pointed into the old layout's runs — the page's, or
        // a frame's whose view was made again; one in a frame whose view
        // stands keeps its positions and its picture.
        relayout_lap("scrolls");
        tab.runs.clear();
        gather_runs(tab.layout.root, tab.runs);
        tab.media_controlled.clear();
        gather_media_controls(tab.layout.root, tab.media_controlled);
        bool keep_selection = false;
        if (tab.selection && tab.selection_frame) {
            std::shared_ptr<FrameView> const view = tab.selection_view.lock();
            keep_selection = view && view_of(tab, tab.selection_frame) == view.get();
        }
        if (!keep_selection) {
            tab.selection.reset();
            tab.selection_frame = nullptr;
            tab.selection_view.reset();
            selecting = false;
        }
        relayout_lap("runs");
        update_matches(tab);
        stop_hints(); // the labels pointed into the old layout
        relayout_lap("matches");
        if (relayout_traced)
            std::cerr << "relayout:" + relayout_line + "\n";
    }

    // --- Frames the reader is inside ----------------------------------------------

    // A live frame's view by its container, at any depth of the frames drawn.
    static FrameView* view_in(DrawnFrames const& frames, dom::Element const* container)
    {
        if (!container)
            return nullptr;
        if (auto const it = frames.find(container); it != frames.end())
            return it->second.view.get();
        for (auto const& [element, drawn] : frames) {
            if (!drawn.view)
                continue;
            if (FrameView* const found = view_in(drawn.view->frames, container))
                return found;
        }
        return nullptr;
    }
    static FrameView* view_of(Tab const& tab, dom::Element const* container) { return view_in(tab.frames, container); }
    static std::shared_ptr<FrameView> shared_view_in(DrawnFrames const& frames, dom::Element const* container)
    {
        if (!container)
            return nullptr;
        if (auto const it = frames.find(container); it != frames.end())
            return it->second.view;
        for (auto const& [element, drawn] : frames) {
            if (!drawn.view)
                continue;
            if (std::shared_ptr<FrameView> found = shared_view_in(drawn.view->frames, container))
                return found;
        }
        return nullptr;
    }

    // The container of the frame drawn live whose document this is, at any
    // depth; null for a document that is no frame's here.
    static dom::Element const* frame_holding_in(DrawnFrames const& frames, dom::Document const& document)
    {
        for (auto const& [element, drawn] : frames) {
            if (!drawn.view)
                continue;
            if (drawn.view->document == &document)
                return element;
            if (dom::Element const* const found = frame_holding_in(drawn.view->frames, document))
                return found;
        }
        return nullptr;
    }

    // Marks a frame's picture stale, and every frame's it is inside, since a
    // frame taken from the cache brings its inner frames' pictures with it.
    static bool mark_stale(DrawnFrames& frames, dom::Element const* container)
    {
        for (auto& [element, drawn] : frames) {
            if (element == container || (drawn.view && mark_stale(drawn.view->frames, container))) {
                drawn.stale = true;
                return true;
            }
        }
        return false;
    }

    // The realm whose document an element is in: a frame's, else the page's.
    bindings::Realm* realm_for(Tab& tab, dom::Element const& element)
    {
        if (FrameView* const view = view_of(tab, frame_holding_in(tab.frames, element.document())))
            return view->realm;
        return tab.realm.get();
    }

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

    static layout::Fragment* fragment_for_mut(layout::Fragment& fragment, dom::Element const* target)
    {
        if (fragment.element == target)
            return &fragment;
        for (layout::Fragment& child : fragment.children) {
            if (layout::Fragment* const found = fragment_for_mut(child, target))
                return found;
        }
        return nullptr;
    }

    // The innermost frame drawn live whose box holds a point of a tree.
    static layout::Fragment* frame_fragment_at(layout::Fragment& fragment, DrawnFrames const& frames, float px, float py)
    {
        if (!reachable_within(fragment, px, py))
            return nullptr;
        for (layout::Fragment& child : fragment.children) {
            if (layout::Fragment* const hit = frame_fragment_at(child, frames, px, py))
                return hit;
        }
        if (!fragment.element || !fragment.image)
            return nullptr;
        auto const it = frames.find(fragment.element);
        if (it == frames.end() || !it->second.view)
            return nullptr;
        layout::Fragment::ImageBox const& box = *fragment.image;
        bool const inside = px >= box.x && px < box.x + box.width && py >= box.y && py < box.y + box.height;
        return inside ? &fragment : nullptr;
    }

    // The live frames under a point of a tree, outermost first, the point
    // carried into each one's document.
    static void frames_under(layout::Fragment& root, DrawnFrames& frames, float px, float py, std::vector<FrameStep>& chain)
    {
        layout::Fragment* const hit = frame_fragment_at(root, frames, px, py);
        if (!hit)
            return;
        auto const it = frames.find(hit->element);
        FrameView& view = *it->second.view;
        float const x = px - hit->image->x;
        float const y = py - hit->image->y + static_cast<float>(view.scroll_y);
        chain.push_back(FrameStep { &view, hit, hit->element, &frames, x, y });
        frames_under(view.layout.root, view.frames, x, y, chain);
    }

    // The live frames under a page point, outermost first; empty over the
    // page itself.
    static std::vector<FrameStep> frames_at(Tab& tab, float px, float py)
    {
        std::vector<FrameStep> chain;
        frames_under(tab.layout.root, tab.frames, px, py, chain);
        return chain;
    }

    static bool frames_to_in(layout::Fragment& root, DrawnFrames& frames, dom::Element const* container,
        std::vector<FrameStep>& chain)
    {
        for (auto& [element, drawn] : frames) {
            if (!drawn.view)
                continue;
            layout::Fragment* const fragment = fragment_for_mut(root, element);
            if (!fragment || !fragment->image)
                continue;
            chain.push_back(FrameStep { drawn.view.get(), fragment, element, &frames, 0, 0 });
            if (element == container || frames_to_in(drawn.view->layout.root, drawn.view->frames, container, chain))
                return true;
            chain.pop_back();
        }
        return false;
    }

    // The live frames down to a container, outermost first; empty when it
    // is not drawn live.
    static std::vector<FrameStep> frames_to(Tab& tab, dom::Element const* container)
    {
        std::vector<FrameStep> chain;
        if (container && !frames_to_in(tab.layout.root, tab.frames, container, chain))
            chain.clear();
        return chain;
    }

    // Where a chain's innermost document has its origin, in page
    // coordinates: a point in that document is the page point less this.
    static std::pair<float, float> origin_of(std::vector<FrameStep> const& chain)
    {
        float x = 0;
        float y = 0;
        for (FrameStep const& step : chain) {
            x += step.fragment->image->x;
            y += step.fragment->image->y - static_cast<float>(step.view->scroll_y);
        }
        return { x, y };
    }

    // Paints a chain's frames again from their views, innermost first, each
    // into its fragment and its keeper, so the page shows the change without
    // a layout; the selection's bands go onto the frame that holds it.
    void repaint_frames(Tab& tab, std::vector<FrameStep> const& chain)
    {
        for (std::size_t i = chain.size(); i-- > 0;) {
            FrameStep const& step = chain[i];
            std::shared_ptr<Bitmap const> picture = step.view->paint();
            if (tab.selection && tab.selection_frame == step.container) {
                Bitmap banded(step.view->width, step.view->height, Color::rgba(0, 0, 0, 0));
                banded.blit(*picture, 0, 0);
                auto const [start, end] = ordered(*tab.selection);
                paint_bands(banded, step.view->runs, start, end, theme.selection, static_cast<float>(step.view->scroll_y), true);
                picture = std::make_shared<Bitmap const>(std::move(banded));
            }
            step.fragment->image->bitmap = picture;
            if (auto const it = step.holder->find(step.container); it != step.holder->end())
                it->second.bitmap = picture;
        }
        text::FontManager::instance().set_page_fonts(tab.fonts);
        dirty.mark();
    }

    // Moves a chain's innermost document down its frame; true when it moved.
    bool scroll_frame_to(Tab& tab, std::vector<FrameStep> const& chain, int y)
    {
        if (chain.empty())
            return false;
        FrameView& view = *chain.back().view;
        int const want = std::clamp(y, 0, view.max_scroll());
        if (want == view.scroll_y)
            return false;
        view.scroll_y = want;
        view.settle_scrolls();
        repaint_frames(tab, chain);
        if (view.realm)
            view.realm->scrolled(nullptr);
        return true;
    }
    // The reader's wheel and keys, which a frame's document may have asked
    // not to be moved by.
    bool scroll_frame_by(Tab& tab, std::vector<FrameStep> const& chain, int dy)
    {
        return !chain.empty() && reader_scrolls(chain.back().view->layout)
            && scroll_frame_to(tab, chain, chain.back().view->scroll_y + dy);
    }

    // Moves a box inside a chain's innermost document; true when it moved.
    bool scroll_frame_box_by(Tab& tab, std::vector<FrameStep> const& chain, layout::Fragment const& box, float dx, float dy)
    {
        if (chain.empty() || !box.element)
            return false;
        FrameView& view = *chain.back().view;
        layout::ScrollOffset const at = layout::scroll_of(box, &view.scrolls);
        layout::ScrollOffset const want { std::clamp(at.x + dx, 0.0f, box.scroll_range_x),
            std::clamp(at.y + dy, 0.0f, box.scroll_range_y) };
        if (want.x == at.x && want.y == at.y)
            return false;
        view.scrolls[box.element] = want;
        view.settle_scrolls();
        repaint_frames(tab, chain);
        if (view.realm)
            view.realm->scrolled(box.element);
        return true;
    }

    // Navigates a window of the tab — a frame's, else the page's — as the
    // document would navigate itself.
    void navigate_document(Tab& tab, dom::Document const& document, net::Url const& url)
    {
        if (FrameView* const view = view_of(tab, frame_holding_in(tab.frames, document))) {
            view->realm->navigate(url);
            return;
        }
        queue(index_of(tab), url, Mode::Push);
    }

    // The view of the frame a link's target names, at any depth; null when
    // no frame drawn live has that name.
    static FrameView* view_named(DrawnFrames const& frames, std::string const& name)
    {
        for (auto const& [element, drawn] : frames) {
            if (!drawn.view)
                continue;
            if (std::optional<std::string> const own = drawn.view->realm->target_name(); own && *own == name)
                return drawn.view.get();
            if (FrameView* const found = view_named(drawn.view->frames, name))
                return found;
        }
        return nullptr;
    }

    // The link under the pointer, followed: in this tab, or, from inside a
    // frame, where its target says — the frame itself, the frame around it,
    // the page, a frame by name, or a new tab.
    void follow_link()
    {
        if (hover_link)
            follow_link_to(net::Url(*hover_link), std::string(hover_link_target), hover_link_frame);
    }

    // A link followed — the one under the pointer, or one the keyboard
    // activated — from the document in `link_frame`'s frame (null: the page).
    void follow_link_to(net::Url const url, std::string const target, dom::Element const* link_frame)
    {
        Tab* const tab = active_tab();
        if (!tab)
            return;
        // The frames down to the link's own, empty for a link on the page.
        std::vector<FrameStep> const chain = frames_to(*tab, link_frame);
        if (link_frame && chain.empty())
            return; // a frame no longer drawn live
        bool const self = target.empty() || ascii_ci_equals(target, "_self");
        if (ascii_ci_equals(target, "_blank")) {
            open_in_front(url);
        } else if (ascii_ci_equals(target, "_top") || (chain.empty() && (self || ascii_ci_equals(target, "_parent")))) {
            open(url);
        } else if (ascii_ci_equals(target, "_parent")) {
            if (chain.size() == 1)
                open(url);
            else
                chain[chain.size() - 2].view->realm->navigate(url);
        } else if (self) {
            chain.back().view->realm->navigate(url);
        } else if (FrameView* const named = view_named(tab->frames, target)) {
            named->realm->navigate(url);
        } else {
            open_in_front(url); // a name no frame goes by: a tab of its own
        }
        dirty.mark();
    }

    // --- Scripts ---------------------------------------------------------------------

    static double wall_ms()
    {
        using namespace std::chrono;
        return static_cast<double>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count())
            / 1000.0;
    }

    double script_now() const { return clock ? clock() : wall_ms(); }

    // The tab a document belongs to. Tabs move when the vector grows, so a
    // hook keeps the document and looks its tab up each time.
    Tab* tab_of(dom::Document const* document)
    {
        for (Tab& tab : tabs) {
            if (tab.document.get() == document)
                return &tab;
        }
        return nullptr;
    }

    // The page in front has an element shown full screen.
    bool page_fullscreen() const
    {
        Tab const* const tab = active_tab();
        if (pages_in_engines)
            return tab && tab->page_fullscreen; // as its engine last said
        return fullscreen_document != nullptr && tab && tab->document.get() == fullscreen_document;
    }

    // The reader leaves the page's full screen (Esc, another tab): the
    // page's element is let go and told, and its hook brings the chrome and
    // the window back — here, if the page is gone or did not answer.
    void leave_fullscreen()
    {
        if (pages_in_engines) {
            // The page that has the screen is told to give it back; what it
            // says then brings the chrome and the window back.
            for (Tab& tab : tabs) {
                if (tab.page_fullscreen)
                    ask(tab, [](Browser& shell) { shell.m_impl->leave_fullscreen(); });
            }
            return;
        }
        if (fullscreen_document == nullptr)
            return;
        if (Tab* const owner = tab_of(fullscreen_document); owner && owner->realm)
            owner->realm->exit_fullscreen();
        if (fullscreen_document != nullptr) {
            fullscreen_document = nullptr;
            window_request = Browser::WindowRequest::ExitFullscreen;
            dirty.mark();
        }
    }

    std::size_t index_of(Tab const& tab) const { return static_cast<std::size_t>(&tab - tabs.data()); }

    // --- A media element's own controls (layout/MediaControls.h) ---------------------

    // The media elements laid out with their controls: what each turn asks
    // the page about (gathered with the runs, after each layout).
    static void gather_media_controls(layout::Fragment const& fragment, std::vector<dom::Element const*>& out)
    {
        if (fragment.media_controls && fragment.element && std::find(out.begin(), out.end(), fragment.element) == out.end())
            out.push_back(fragment.element);
        for (layout::Fragment const& child : fragment.children)
            gather_media_controls(child, out);
    }

    // The controls' box under a page point, and whose it is.
    struct MediaControlsAt {
        dom::Element const* element = nullptr;
        layout::Fragment::MediaControlsBox box;
    };
    static void find_media_controls(layout::Fragment const& fragment, float px, float py, std::optional<MediaControlsAt>& out)
    {
        if (fragment.media_controls && fragment.element) {
            layout::Fragment::MediaControlsBox const& box = *fragment.media_controls;
            if (px >= box.x && px < box.x + box.width && py >= box.y && py < box.y + box.height)
                out = MediaControlsAt { fragment.element, box };
        }
        for (layout::Fragment const& child : fragment.children)
            find_media_controls(child, px, py, out);
    }
    std::optional<MediaControlsAt> media_controls_at(Tab const& tab, float px, float py) const
    {
        std::optional<MediaControlsAt> found;
        find_media_controls(tab.layout.root, px, py, found);
        return found;
    }
    std::optional<MediaControlsAt> media_controls_of(Tab const& tab, dom::Element const* element) const
    {
        std::optional<MediaControlsAt> found;
        std::function<void(layout::Fragment const&)> walk = [&](layout::Fragment const& fragment) {
            if (fragment.media_controls && fragment.element == element)
                found = MediaControlsAt { element, *fragment.media_controls };
            for (layout::Fragment const& child : fragment.children)
                walk(child);
        };
        walk(tab.layout.root);
        return found;
    }

    static constexpr double media_bar_linger_ms = 2500; // a playing video's bar, after the pointer last moved over it

    std::shared_ptr<layout::MediaControlsView>& media_view(Tab& tab, dom::Element const* element)
    {
        return tab.controls.media[element];
    }

    // Each turn: what every element's controls show, from the page; a view
    // made for an element is laid out (its boxes held the look of one never
    // played), a change the reader can see is painted.
    void update_media_controls(Tab& tab)
    {
        if (!tab.realm || !tab.document || tab.media_controlled.empty())
            return;
        double const now = script_now();
        bool repaint = false;
        std::vector<dom::Element const*> fresh;
        for (dom::Element const* element : tab.media_controlled) {
            if (!element->is_connected())
                continue;
            std::optional<bindings::MediaStatus> const status = tab.realm->media_status(*element);
            if (!status)
                continue;
            std::shared_ptr<layout::MediaControlsView>& slot = media_view(tab, element);
            if (!slot) {
                slot = std::make_shared<layout::MediaControlsView>();
                fresh.push_back(element);
            }
            layout::MediaControlsView next = *slot;
            next.paused = status->paused;
            next.ended = status->ended;
            next.waiting = status->waiting;
            next.muted = status->muted;
            next.failed = status->failed;
            next.fullscreen = status->fullscreen;
            next.volume = status->volume;
            next.duration = status->duration;
            next.buffered = status->buffered;
            next.position = status->position;
            next.focused = tab.controls.focused == element;
            if (element->is_html("video")) {
                auto const until = tab.media_bar_until.find(element);
                bool const lingering = until != tab.media_bar_until.end() && now < until->second;
                next.bar_shown = next.paused || next.ended || next.focused || next.scrubbing.has_value() || lingering
                    || (media_drag && media_drag->element == element);
            }
            // The position counts where it shows: the second written and the
            // thumb's place along the line, to a few hundred steps.
            auto const shown = [](layout::MediaControlsView const& v) {
                double const share = std::isfinite(v.duration) && v.duration > 0 ? v.position / v.duration : 0;
                return std::pair { static_cast<long>(std::floor(v.position)), static_cast<long>(std::lround(share * 600)) };
            };
            layout::MediaControlsView same_place = next;
            same_place.position = slot->position;
            if (!(same_place == *slot) || shown(next) != shown(*slot))
                repaint = true;
            *slot = std::move(next);
        }
        if (!fresh.empty()) {
            tab.layout_cache->drop(fresh);
            relayout(tab);
            dirty.mark();
        } else if (repaint) {
            dirty.mark();
        }
    }

    // A press on an element's controls: what it does, before anything else
    // the shell would do with it. True when the controls took it.
    bool press_media_controls(Tab& tab, float px, float py)
    {
        std::optional<MediaControlsAt> const at = media_controls_at(tab, px, py);
        if (!at || !tab.realm)
            return false;
        std::shared_ptr<layout::MediaControlsView>& view = media_view(tab, at->element);
        layout::MediaControlsView const looks = view ? *view : layout::MediaControlsView {};
        layout::MediaControlsGeometry const g = layout::media_controls_geometry(at->box.x, at->box.y, at->box.width, at->box.height,
            at->box.video, at->box.scale, looks, at->box.fonts);
        // A video whose bar is down: the press brings it up and does what a
        // press on the picture does.
        layout::MediaControlsHit const hit = layout::media_controls_hit(g, at->box.video, looks, px, py);
        tab.media_bar_until[at->element] = script_now() + media_bar_linger_ms;
        using Part = layout::MediaControlsPart;
        switch (hit.part) {
        case Part::None:
            return true; // the bar's own face
        case Part::Body:
        case Part::Play:
            tab.realm->media_action(*at->element, bindings::MediaAction::TogglePlay);
            break;
        case Part::Mute:
            tab.realm->media_action(*at->element, bindings::MediaAction::ToggleMute);
            break;
        case Part::Fullscreen:
            tab.realm->media_action(*at->element, bindings::MediaAction::ToggleFullscreen);
            break;
        case Part::Timeline:
            media_drag = MediaDrag { at->element, Part::Timeline };
            if (view)
                view->scrubbing = hit.along;
            if (std::isfinite(looks.duration))
                tab.realm->media_action(*at->element, bindings::MediaAction::SeekTo, hit.along * looks.duration);
            break;
        case Part::Volume:
            media_drag = MediaDrag { at->element, Part::Volume };
            tab.realm->media_action(*at->element, bindings::MediaAction::SetVolume, hit.along);
            break;
        }
        update_media_controls(tab);
        dirty.mark();
        return true;
    }

    // The timeline or the volume held and moved: it follows the pointer
    // along its own line, wherever the pointer goes.
    void drag_media_controls(Tab& tab, float px)
    {
        if (!media_drag || !tab.realm)
            return;
        std::optional<MediaControlsAt> const at = media_controls_of(tab, media_drag->element);
        std::shared_ptr<layout::MediaControlsView>& view = media_view(tab, media_drag->element);
        if (!at || !view)
            return;
        layout::MediaControlsGeometry const g = layout::media_controls_geometry(at->box.x, at->box.y, at->box.width, at->box.height,
            at->box.video, at->box.scale, *view, at->box.fonts);
        layout::MediaControlsGeometry::Box const& track = media_drag->part == layout::MediaControlsPart::Timeline ? g.timeline : g.volume;
        if (track.width <= 0)
            return;
        double const along = std::clamp(static_cast<double>((px - track.x) / track.width), 0.0, 1.0);
        if (media_drag->part == layout::MediaControlsPart::Timeline) {
            view->scrubbing = along;
            if (std::isfinite(view->duration))
                tab.realm->media_action(*media_drag->element, bindings::MediaAction::SeekTo, along * view->duration);
        } else {
            tab.realm->media_action(*media_drag->element, bindings::MediaAction::SetVolume, along);
        }
        tab.media_bar_until[media_drag->element] = script_now() + media_bar_linger_ms;
        update_media_controls(tab);
        dirty.mark();
    }

    void release_media_controls(Tab& tab)
    {
        if (!media_drag)
            return;
        if (std::shared_ptr<layout::MediaControlsView>& view = media_view(tab, media_drag->element))
            view->scrubbing.reset();
        media_drag.reset();
        update_media_controls(tab);
        dirty.mark();
    }

    // The pointer over a page: which part of which controls it is over —
    // what lights up, and a video's bar brought up for a while.
    void hover_media_controls(Tab& tab, std::optional<std::pair<float, float>> point)
    {
        if (tab.media_controlled.empty())
            return;
        std::optional<MediaControlsAt> const at = point ? media_controls_at(tab, point->first, point->second) : std::nullopt;
        for (auto& [element, view] : tab.controls.media) {
            if (!view)
                continue;
            layout::MediaControlsPart part = layout::MediaControlsPart::None;
            if (at && at->element == element) {
                layout::MediaControlsGeometry const g = layout::media_controls_geometry(at->box.x, at->box.y, at->box.width, at->box.height,
                    at->box.video, at->box.scale, *view, at->box.fonts);
                part = layout::media_controls_hit(g, at->box.video, *view, point->first, point->second).part;
                if (at->box.video) {
                    tab.media_bar_until[element] = script_now() + media_bar_linger_ms;
                    if (!view->bar_shown) {
                        view->bar_shown = true;
                        dirty.mark();
                    }
                }
            }
            if (view->hover != part) {
                view->hover = part;
                dirty.mark();
            }
        }
    }

    // Keys on a focused media element with controls, which the page's
    // keydown left alone: as Firefox takes them — space and k play and
    // pause, the arrows seek by five seconds and step the volume, m mutes,
    // f goes full screen, Home and End go to either end.
    bool media_key(Tab& tab, dom::Element const* focused, KeyEvent const& key)
    {
        if (!focused || !tab.realm || key.ctrl || key.alt || !focused->has_attribute("controls")
            || !(focused->is_html("video") || focused->is_html("audio")))
            return false;
        std::optional<bindings::MediaStatus> const status = tab.realm->media_status(*focused);
        if (!status)
            return false;
        using bindings::MediaAction;
        auto act = [&](MediaAction action, double value = 0) {
            tab.realm->media_action(*focused, action, value);
            tab.media_bar_until[focused] = script_now() + media_bar_linger_ms;
            update_media_controls(tab);
            dirty.mark();
            return true;
        };
        switch (key.key) {
        case Key::Space: return act(MediaAction::TogglePlay);
        case Key::Left: return act(MediaAction::SeekBy, -5);
        case Key::Right: return act(MediaAction::SeekBy, 5);
        case Key::Up: return act(MediaAction::SetVolume, std::min(1.0, status->volume + 0.1));
        case Key::Down: return act(MediaAction::SetVolume, std::max(0.0, status->volume - 0.1));
        case Key::Home: return act(MediaAction::SeekTo, 0);
        case Key::End:
            return std::isfinite(status->duration) ? act(MediaAction::SeekTo, status->duration) : false;
        case Key::Letter:
            if (key.letter == U'K')
                return act(MediaAction::TogglePlay);
            if (key.letter == U'M')
                return act(MediaAction::ToggleMute);
            if (key.letter == U'F' && focused->is_html("video"))
                return act(MediaAction::ToggleFullscreen);
            return false;
        default: return false;
        }
    }

    // The pictures the page's video elements show now: a new bitmap (the
    // first, or a new size) is laid out; a new frame written into the same
    // one is painted. A video that no longer shows one leaves the layout.
    void take_video_frames(Tab& tab)
    {
        if (!tab.realm || !tab.document)
            return;
        std::vector<bindings::VideoFrame> const pictures = tab.realm->video_frames();
        if (pictures.empty() && tab.videos_seen.empty())
            return;
        bool lay_out = false;
        std::unordered_map<dom::Element const*, std::pair<std::uint64_t, std::uint64_t>> seen;
        std::unordered_map<Bitmap const*, std::shared_ptr<media::VideoPipeline>> layers;
        for (bindings::VideoFrame const& video : pictures) {
            auto const before = tab.videos_seen.find(video.element);
            if (before == tab.videos_seen.end() || before->second.first != video.shape || !tab.images.contains(video.element)) {
                tab.images[video.element] = layout::PageImage { video.bitmap, 1 };
                lay_out = true;
            } else if (before->second.second != video.frames && !video.layer) {
                video_dirty = true; // (a picture a compositor shows is nothing for the page to paint)
            }
            if (video.layer)
                layers[video.bitmap.get()] = video.layer;
            seen[video.element] = { video.shape, video.frames };
        }
        if (layers != tab.video_pipelines) {
            // Another set of places to leave open: painted again, whole.
            tab.video_pipelines = std::move(layers);
            tab.shown_apart.clear();
            for (auto const& [bitmap, pipeline] : tab.video_pipelines)
                tab.shown_apart.push_back(bitmap);
            dirty.mark();
        }
        for (auto const& [element, last] : tab.videos_seen) {
            if (!seen.contains(element)) {
                tab.images.erase(element);
                lay_out = true;
            }
        }
        tab.videos_seen = std::move(seen);
        if (lay_out) {
            relayout(tab);
            dirty.mark();
        }
    }

    // A tab that is not the one shown still says what its page is called:
    // the title is read again when the page's scripts have changed the tree
    // since it last was — and nothing else of the page is brought up to date
    // until the tab is shown.
    void keep_title(Tab& tab)
    {
        if (!tab.document || !tab.realm || tab.title_mutations == tab.realm->tree_mutation_count())
            return;
        tab.title_mutations = tab.realm->tree_mutation_count();
        HistoryEntry* const entry = tab.current();
        if (!entry || entry->unloaded)
            return;
        std::string title = find_title(*tab.document);
        if (title != entry->title) {
            entry->title = std::move(title);
            dirty.mark();
        }
    }

    // What moved since the page was last styled reaches its boxes only
    // through the styles — its animations' steps, attributes layout does not
    // read — at the size it was laid out for: the styles are
    // brought up to date, and when what changed is only painted the boxes
    // as laid out take it (layout::restyle_in_place) — a spinner's turn
    // costs its restyle and a paint, not a layout of the page. Otherwise
    // the page is refreshed the whole way (refresh_page: a new background
    // picture is fetched there). False when anything else changed, or the
    // boxes could not take the change.
    bool restyle_alone(Tab& tab)
    {
        std::uint64_t const tree = tab.realm->tree_mutation_count();
        std::uint64_t const own_styles = tab.realm->style_mutation_count();
        bool const alone = tab.page_mutations != ~std::uint64_t(0) && tab.style_set && tab.page_style_mutations <= own_styles
            && tree - tab.page_mutations == own_styles - tab.page_style_mutations;
        ChromeLayout const c = layout_chrome();
        if (!alone || tab.laid_out_width != c.content.width || tab.laid_out_height != c.content.height
            || tab.laid_out_scale != scale) {
            static bool const traced_not = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
            if (traced_not)
                std::cerr << "restyle alone: " + trace_stamp() + "no: " + std::to_string(tree - tab.page_mutations) + " changes, "
                        + std::to_string(own_styles - tab.page_style_mutations) + " of styles\n";
            return false;
        }
        std::optional<css::RestyleOutcome> const outcome = restyle(tab);
        tab.page_mutations = tree;
        tab.page_style_mutations = own_styles;
        bool kept = false;
        if (outcome && !outcome->whole && !outcome->layout) {
            Stopwatch const laying_out(profile.relayout_ms);
            kept = layout::restyle_in_place(tab.layout, outcome->repainted, tab.styles, &tab.images);
        }
        static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
        if (traced && outcome)
            std::cerr << "restyle alone: " + trace_stamp() + std::to_string(outcome->computed) + " computed, "
                    + (outcome->whole ? "whole" : outcome->layout ? "boxes move (" + outcome->moved + ")" : std::to_string(outcome->repainted.size()) + " repainted")
                    + (kept ? ", layout kept\n" : ", laid out\n");
        if (!kept)
            return false; // the whole way: new pictures fetched, the sheets, the layout
        ++profile.layouts_kept;
        return true;
    }

    // A wheel step sent to the page in front, numbered, and shown at once
    // by moving the page's last picture (scrolled_to), not when the page's
    // thread gets to it.
    std::uint64_t note_wheel(int delta)
    {
        double const now = script_now();
        std::optional<double> const shown_at = smooth.running ? std::optional<double>(glide_at(now)) : std::nullopt;
        std::optional<int> const before = wheel_target();
        std::uint64_t const step = ++wheels_numbered;
        if (wheels_sent.size() >= 4096)
            wheels_sent.pop_front();
        wheels_sent.emplace_back(step, delta);
        if (std::optional<int> const after = wheel_target()) {
            double const from = shown_at ? *shown_at : static_cast<double>(before.value_or(*after));
            smooth = SmoothScroll { from, static_cast<double>(*after), now, from != static_cast<double>(*after) };
        }
        static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
        if (traced)
            std::cerr << "wheel: " + trace_stamp() + "step " + std::to_string(step) + " by " + std::to_string(delta)
                    + (shown_scroll ? " picture at " + std::to_string(shown_scroll->scroll_y) + " took " + std::to_string(shown_scroll->wheels_applied)
                                    : std::string(" no picture to scroll"))
                    + (smooth.running ? " gliding " + std::to_string(static_cast<int>(smooth.from)) + " to " + std::to_string(static_cast<int>(smooth.to)) : std::string()) + "\n";
        content_dirty = true;
        return step;
    }

    // Whether the window may move the page in front for a wheel at this
    // point of it (the page's part of the window) before the page has heard
    // it: not over a wheel listener that may cancel it or a box that would
    // take it itself — those the page decides, and the window shows what it
    // did once its picture comes.
    bool may_scroll_ahead(int px, int py) const
    {
        if (!shown_scroll)
            return true;
        if (shown_scroll->wheel_everywhere)
            return false;
        int const page_y = py + scrolled_to().value_or(shown_scroll->scroll_y);
        for (Rect const& region : shown_scroll->wheel_regions) {
            if (region.contains(px, page_y))
                return false;
        }
        return true;
    }

    // Where the wheel steps sent take the page in front: where its picture
    // stood, moved by the steps it had not taken, within how far it goes.
    std::optional<int> wheel_target() const
    {
        if (!shown_scroll || shown_scroll->bands.empty())
            return std::nullopt;
        long long moved = 0;
        for (auto const& [step, delta] : wheels_sent) {
            if (step > shown_scroll->wheels_applied)
                moved += delta;
        }
        return static_cast<int>(std::clamp<long long>(shown_scroll->scroll_y + moved, 0, shown_scroll->max_scroll));
    }

    double glide_at(double now) const
    {
        double const t = std::clamp((now - smooth.started_ms) / smooth_scroll_ms, 0.0, 1.0);
        double const eased = 1 - (1 - t) * (1 - t) * (1 - t);
        return smooth.from + (smooth.to - smooth.from) * eased;
    }

    // The glide's next frame, while it runs.
    bool advance_glide()
    {
        if (!smooth.running)
            return false;
        content_dirty = true;
        if (script_now() - smooth.started_ms >= smooth_scroll_ms)
            smooth.running = false;
        return true;
    }

    // Where the window shows the page in front while the page has not yet
    // taken every wheel step sent it: where its picture stood, moved by the
    // steps after those, within how far it can go. None when that is where
    // the page's own picture stands.
    std::optional<int> scrolled_to() const
    {
        if (!shown_scroll || shown_scroll->bands.empty() || (shown_patches && !shown_patches->empty()))
            return std::nullopt;
        double const now = script_now();
        std::optional<int> at;
        if (smooth.running && now - smooth.started_ms < smooth_scroll_ms)
            at = static_cast<int>(std::lround(glide_at(now)));
        else if (!wheels_sent.empty())
            at = wheel_target();
        if (!at || *at == shown_scroll->scroll_y)
            return std::nullopt;
        return at;
    }

    // Styles and layout are brought up to date with what scripts changed
    // since they were last computed. Called before anything reads them.
    void ensure_fresh(Tab& tab)
    {
        if (!tab.document)
            return;
        if (tab.realm && tab.page_mutations != tab.realm->tree_mutation_count()) {
            if (!restyle_alone(tab))
                refresh_page(tab); // styles and layout both, for the viewport as it is
            dirty.covered();
            return;
        }
        // Laid out for another viewport — the window has changed size or
        // scale since, or the find bar or the developer tools took room.
        ChromeLayout const c = layout_chrome();
        if (tab.laid_out_width != c.content.width || tab.laid_out_height != c.content.height
            || tab.laid_out_scale != scale) {
            restyle(tab, true);
            relayout(tab);
            // The page hears of it: innerWidth, resize, its media queries.
            if (tab.realm) {
                css::MediaContext const media = media_context();
                tab.realm->viewport_changed(static_cast<float>(to_css_px(media.width)), static_cast<float>(to_css_px(media.height)));
            }
            if (&tab == active_tab())
                refresh_hover();
            dirty.mark();
        }
    }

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
    static bool holds_anywhere(dom::Node const& root, dom::Element const* wanted)
    {
        if (&root == wanted)
            return true;
        if (root.is_element()) {
            if (dom::ShadowRoot const* const shadow = static_cast<dom::Element const&>(root).shadow_root(); shadow && holds_anywhere(*shadow, wanted))
                return true;
        }
        for (dom::Node const* child : root.children()) {
            if (holds_anywhere(*child, wanted))
                return true;
        }
        return false;
    }
    static bool frames_hold_anywhere(DrawnFrames const& frames, dom::Element const* wanted)
    {
        for (auto const& [element, drawn] : frames) {
            if (drawn.view && drawn.view->document
                && (holds_anywhere(*drawn.view->document, wanted) || frames_hold_anywhere(drawn.view->frames, wanted)))
                return true;
        }
        return false;
    }

    // Every turn of the thread the pages are on: each tab's tree brought up
    // to date for the bridge while a tool is there (one atomic read while
    // none is), then what the tool asked done. A tab whose styles and
    // layout are behind its scripts (one not shown) keeps the tree it had.
    void serve_accessibility()
    {
        if (!PageAccessibility::wanted()) {
            for (Tab& tab : tabs)
                tab.accessibility.reset();
            return;
        }
        std::function<void()> wake;
        if (engine_self && engine_self->threaded) {
            wake = [engine = engine_self] {
                {
                    std::lock_guard<std::mutex> const lock(engine->mutex);
                    engine->poked = true;
                }
                engine->wake.notify_one();
            };
        } else {
            wake = [] { platform::wake_accessibility_window(); };
        }
        Tab const* const shown = shown_tab();
        std::vector<std::pair<std::size_t, AccessibilityAction>> actions;
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            Tab& tab = tabs[i];
            if (!tab.document || (tab.realm && tab.page_mutations != tab.realm->tree_mutation_count()))
                continue;
            if (!tab.accessibility)
                tab.accessibility = std::make_unique<PageAccessibility>();
            PageAccessibility::Turn turn;
            turn.document = tab.document.get();
            turn.styles = &tab.styles;
            turn.root = &tab.layout.root;
            turn.controls = &tab.controls;
            turn.frames = &tab.frames;
            // The fragments are in page coordinates, with the boxes' own
            // scrolling and what is fixed or sticks moved for the page's
            // (settle_scrolls): the boxes are read again when it moves, and
            // the view says the page's scroll, which the painter takes off.
            turn.layout_generation = profile.relayouts * 1000003u + profile.restyles * 7919u + static_cast<std::uint64_t>(tab.scroll_y);
            turn.view.scroll_y = static_cast<float>(tab.scroll_y);
            HistoryEntry const* const entry = tab.current();
            bool const loading = tab.navigating.has_value()
                || std::any_of(pending.begin(), pending.end(), [i](Pending const& load) { return load.tab == i; });
            turn.view.shown = &tab == shown;
            turn.view.loading = loading;
            turn.view.url = entry ? entry->final_url.serialize() : std::string();
            turn.view.title = entry ? entry->title : std::string();
            if (entry && !entry->content_type.empty())
                turn.view.mime_type = entry->content_type.substr(0, entry->content_type.find(';'));
            turn.loaded = !loading;
            std::vector<AccessibilityAction> asked;
            AccessibilitySink sink;
            sink.into = &asked;
            tab.accessibility->turn(turn, &sink, wake);
            for (AccessibilityAction& action : asked)
                actions.emplace_back(i, std::move(action));
        }
        // An action may open or close tabs: each is done only where its
        // element is still in the page of the tab at that place.
        for (auto& [index, action] : actions) {
            if (index >= tabs.size() || !tabs[index].document
                || !(holds_anywhere(*tabs[index].document, action.element) || frames_hold_anywhere(tabs[index].frames, action.element)))
                continue;
            do_accessibility_action(tabs[index], action);
        }
    }

    void do_accessibility_action(Tab& tab, AccessibilityAction const& action)
    {
        dom::Element& element = *action.element;
        using Kind = AccessibilityAction::Kind;
        switch (action.kind) {
        case Kind::Focus:
            focus_by_keyboard(tab, element);
            break;
        case Kind::Click:
            if (layout::is_control(element)) {
                layout::ControlKind const kind = layout::control_kind(element);
                if (kind == layout::ControlKind::Checkbox || kind == layout::ControlKind::Radio) {
                    // As Space on it: the state set ahead of the click, back
                    // if the page cancels it, input and change after.
                    std::optional<PreActivation> const pre = pre_activate(tab, element);
                    bindings::Realm* const realm = realm_for(tab, element);
                    bool const proceed = !realm || realm->dispatch_event(&element, "click", bindings::Realm::EventInit { true, true, true });
                    if (pre && !proceed)
                        undo_pre_activation(tab, *pre);
                    else if (pre && pre->changed)
                        fire_input_and_change(tab, element);
                    relayout(tab);
                    dirty.mark();
                    break;
                }
                if (kind == layout::ControlKind::File) {
                    choose_files(tab, element);
                    break;
                }
                if (layout::is_text_kind(kind)) {
                    focus_by_keyboard(tab, element);
                    break;
                }
            }
            // A link followed, a button pressed, a summary toggled: as Enter
            // on it, its click and then what it does.
            {
                KeyEvent enter;
                enter.key = Key::Enter;
                keyboard_activate(tab, element, enter);
            }
            break;
        case Kind::SetValue:
            if (layout::is_control(element) && layout::is_text_kind(layout::control_kind(element))) {
                // Typed over what is there: beforeinput, the value, input;
                // then committed, as leaving the field commits it: change.
                focus_control(tab, &element, true);
                std::size_t const length = field_text(tab, element).size();
                field_edit(tab, element, "insertReplacementText", 0, length, decode_utf8(action.value));
                commit_text_change(tab);
            } else if (layout::is_control(element)) {
                layout::ControlState& state = state_of(tab, element);
                state.value = action.value;
                restyle_value(tab, element);
                relayout(tab);
                dirty.mark();
                fire_input_and_change(tab, element);
            }
            break;
        case Kind::ScrollIntoView:
            // Its box (page coordinates) brought into the content area when
            // any of it is outside, its top at the area's top.
            if (layout::Fragment const* const box = fragment_for(tab.layout.root, &element)) {
                ChromeLayout const c = layout_chrome();
                float const top = box->y - static_cast<float>(tab.scroll_y);
                if (top < 0 || top + box->height > static_cast<float>(c.content.height))
                    set_scroll(tab, static_cast<int>(box->y));
            }
            break;
        case Kind::SetSelection:
            if (layout::is_control(element) && layout::is_text_kind(layout::control_kind(element))) {
                std::size_t const length = field_text(tab, element).size();
                dom::forms::TextSelection selection;
                selection.start = std::min<std::size_t>(action.start, length);
                selection.end = std::clamp<std::size_t>(action.end, selection.start, length);
                selection.direction = dom::forms::TextSelection::Direction::Forward;
                focus_control(tab, &element, true);
                state_of(tab, element).selection = selection;
                relayout(tab);
                dirty.mark();
            }
            break;
        }
    }

    // Asks the loader for one of a page's resources AHEAD of the page's own
    // asking, so that what a page names is fetched together and not one
    // after another — for a page of the web, and only what its policy would
    // let go as it stands. The page's own request, which follows, claims
    // what came and is still judged by its guard.
    // `policy` is the page's: the tab's own once the page is in it, the one
    // its headers state while it is still on its way. The ticket, for
    // whoever wants to know when it has come; null when nothing was asked.
    std::shared_ptr<net::FetchTicket> ask_ahead(Tab& tab, net::Url const& page_url, net::Url url, net::ResourceKind kind,
        net::ContentSecurityPolicy const* policy, std::string_view nonce = {})
    {
        if (page_url.scheme != "http" && page_url.scheme != "https")
            return nullptr;
        std::string const asked_as = url.serialize(true); // the name a page's pass looks a picture up by
        if (policy) {
            if (policy->upgrade_insecure_requests())
                url = net::upgraded_insecure(url);
            if (!policy->empty() && !policy->allows_quietly(kind, url, nonce))
                return nullptr;
        }
        // A script is parsed the moment it has come, on another thread, for
        // the page that will run it (every engine parses off the main thread
        // what it can): its bytes are offered under the address the page's
        // parse will run it by.
        std::function<void(net::FetchResult const&)> arrived;
        if (kind == net::ResourceKind::Script) {
            if (!tab.scripts_ahead)
                tab.scripts_ahead = std::make_shared<js::ScriptPreparer>();
            arrived = [preparer = std::weak_ptr<js::ScriptPreparer>(tab.scripts_ahead), name = url.serialize()](net::FetchResult const& result) {
                if (!result.response || result.response->status != 200)
                    return;
                if (std::shared_ptr<js::ScriptPreparer> const held = preparer.lock())
                    held->offer(name, std::string(result.response->body.begin(), result.response->body.end()));
            };
        }
        // A picture likewise is decoded the moment it has come, on the
        // thread that fetched it, for the passes over the page's pictures.
        if (kind == net::ResourceKind::Image) {
            arrived = [decodes = std::weak_ptr<PictureDecodes>(tab.pictures_ahead), name = asked_as](net::FetchResult const& result) {
                if (!result.response || result.response->status != 200)
                    return;
                if (std::shared_ptr<PictureDecodes> const held = decodes.lock())
                    held->offer(name, result.response->body);
            };
        }
        return loader.prefetch(url, page_url, referrer_for(&page_url, url), kind, tab.container, std::move(arrived));
    }

    // The stylesheets and the scripts a document's markup names, asked for
    // before it is parsed (html::scan_for_preloads). A policy the document
    // states in a <meta> is read here as the parser will read it, over the
    // one its headers gave, so what it forbids is never asked for and what
    // it allows is on its way before the parser wants it: a page that
    // states one used to be left alone, and its every script was then
    // fetched on this thread, one after the other, as the parser met them.
    std::vector<std::shared_ptr<net::FetchTicket>> ask_ahead_for_markup(Tab& tab, net::Url const& page_url,
        std::string_view source, net::ContentSecurityPolicy const* policy)
    {
        if (page_url.scheme != "http" && page_url.scheme != "https")
            return {};
        return ask_ahead_for_scan(tab, page_url, html::scan_for_preloads(source), policy);
    }

    std::vector<std::shared_ptr<net::FetchTicket>> ask_ahead_for_scan(Tab& tab, net::Url const& page_url,
        html::PreloadScan const& scan, net::ContentSecurityPolicy const* policy)
    {
        std::vector<std::shared_ptr<net::FetchTicket>> asked;
        std::optional<net::ContentSecurityPolicy> with_meta;
        if (!scan.meta_policies.empty()) {
            with_meta.emplace(policy ? *policy : net::ContentSecurityPolicy(page_url));
            for (std::string const& content : scan.meta_policies)
                with_meta->add_meta(content);
            policy = &*with_meta;
        }
        std::optional<net::Url> const based
            = scan.base_href.empty() ? std::optional<net::Url>(page_url) : net::parse_url(scan.base_href, &page_url);
        net::Url const& base = based ? *based : page_url;
        for (html::Preload const& resource : scan.resources) {
            std::optional<net::Url> const url = net::parse_url(resource.url, &base);
            if (!url)
                continue;
            net::ResourceKind kind = net::ResourceKind::Stylesheet;
            switch (resource.kind) {
            case html::Preload::Kind::Preconnect:
            case html::Preload::Kind::DnsPrefetch:
                // A connection warmed, or a name looked up: nothing is
                // fetched, so nothing waits on it.
                if (page_url.scheme == "http" || page_url.scheme == "https")
                    loader.preconnect(*url, page_url, resource.kind == html::Preload::Kind::DnsPrefetch, tab.container);
                continue;
            case html::Preload::Kind::Script: kind = net::ResourceKind::Script; break;
            case html::Preload::Kind::Stylesheet: kind = net::ResourceKind::Stylesheet; break;
            case html::Preload::Kind::Font: kind = net::ResourceKind::Font; break;
            case html::Preload::Kind::Image: kind = net::ResourceKind::Image; break;
            }
            if (std::shared_ptr<net::FetchTicket> ticket = ask_ahead(tab, page_url, *url, kind, policy, resource.nonce)) {
                // A page's parse waits for the sheets and scripts its tags
                // name; what a hint asked for is taken when the page asks.
                if (!resource.hint)
                    asked.push_back(std::move(ticket));
            }
        }
        return asked;
    }

    // The same while the document is still arriving — the speculative scan
    // every engine runs over the bytes as they come, so that the scripts
    // and stylesheets a page's head names are on their way before its body
    // has come. Each time the body has grown by a step, what has come is
    // decoded and scanned on a thread of its own, up to its last whole tag;
    // what the scan finds is asked for here, under the policy the
    // response's headers state. The loader asks for each address once, so
    // the scan of the whole document after it asks again for nothing.
    static constexpr std::size_t arriving_scan_step = 16 * 1024;

    void scan_arriving(Tab& tab, Navigating& navigating)
    {
        if (!navigating.tap || navigating.entry)
            return;
        if (navigating.scanning.valid()) {
            if (navigating.scanning.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return;
            std::optional<ArrivingScan> const found = navigating.scanning.get();
            if (found && (found->url.scheme == "http" || found->url.scheme == "https")) {
                net::ContentSecurityPolicy policy(found->url);
                for (std::string const& header : found->policies)
                    policy.add_header(header, false);
                ask_ahead_for_scan(tab, found->url, found->scan, &policy);
            }
        }
        std::size_t const arrived = navigating.tap->size();
        if (arrived < navigating.scanned_bytes + arriving_scan_step)
            return;
        navigating.scanned_bytes = arrived;
        navigating.scanning = std::async(std::launch::async, [tap = navigating.tap]() -> std::optional<ArrivingScan> {
            net::BodyTap::Snapshot const sofar = tap->snapshot();
            std::optional<std::vector<std::uint8_t>> const decoded
                = net::decode_content_prefix(sofar.encoding, sofar.raw, 64u * 1024u * 1024u);
            if (!decoded)
                return std::nullopt;
            std::string_view source(reinterpret_cast<char const*>(decoded->data()), decoded->size());
            std::size_t const last_tag = source.rfind('>');
            if (last_tag == std::string_view::npos)
                return std::nullopt;
            return ArrivingScan { html::scan_for_preloads(source.substr(0, last_tag + 1)), sofar.url, sofar.policies };
        });
    }

    // How many of a page's pictures one pass fetches: the page shows after
    // the first pass, and takes the rest a pass per tick.
    static constexpr std::size_t images_per_pass = 64;

    // A page's pictures fetched through the loader with the page as first
    // party, under its policy's guard, each noted with where it came from.
    ImageFetcher image_fetcher(Tab& tab)
    {
        HistoryEntry const* const entry = tab.current();
        net::Url const page_url = entry ? entry->final_url : net::Url {};
        net::ContentSecurityPolicy* const policy = tab.policy.get();
        std::string const container = tab.container;
        std::shared_ptr<PictureOrigins> const origins = tab.picture_origins;
        return [this, page_url, policy, container, origins](net::Url const& url) -> std::optional<std::vector<std::uint8_t>> {
            net::RequestGuard const guard = policy ? policy->guard(net::ResourceKind::Image) : net::RequestGuard {};
            net::FetchResult result = loader.load_subresource(url, page_url, referrer_for(&page_url, url),
                net::ResourceKind::Image, guard, container);
            if (!result.response || result.response->status != 200)
                return std::nullopt;
            note_picture_origin(*origins, url, *result.response);
            return std::move(result.response->body);
        };
    }

    // Whether a picture's source can be had without waiting: not while a
    // fetch asked ahead for it is still on its way.
    std::function<bool(net::Url const&)> picture_arrived(Tab& tab)
    {
        net::ContentSecurityPolicy const* const policy = tab.policy.get();
        bool const upgrades = policy && policy->upgrade_insecure_requests();
        std::string const container = tab.container;
        return [this, upgrades, container](net::Url const& url) {
            return !loader.ahead_pending(upgrades ? net::upgraded_insecure(url) : url, net::ResourceKind::Image, container);
        };
    }

    // Whether the pictures a page still owes are worth a pass now: some of
    // those on their way have come — taken a batch at a time, a tenth of a
    // second apart, since every pass lays the page out again — or none was
    // asked for ahead, and the pass fetches them itself as it always did.
    static bool pictures_ready(Tab const& tab)
    {
        if (!tab.images_owed)
            return false;
        if (!tab.pictures_asked_ahead)
            return true;
        bool const spaced = std::chrono::steady_clock::now() - tab.pictures_taken_at >= std::chrono::milliseconds(100);
        // None of them followed any more, yet some still owed: they are on
        // their way on somebody else's asking (another tab's, an older
        // load's). Looked for again at the same unhurried pace.
        if (tab.pictures_coming.empty())
            return spaced;
        bool const all = std::all_of(tab.pictures_coming.begin(), tab.pictures_coming.end(),
            [](std::shared_ptr<net::FetchTicket> const& ticket) { return ticket->done(); });
        bool const any = std::any_of(tab.pictures_coming.begin(), tab.pictures_coming.end(),
            [](std::shared_ptr<net::FetchTicket> const& ticket) { return ticket->done(); });
        return all || (any && spaced);
    }

    // The next pass over a page's pictures, for a page shown before all of
    // them were in: the page is laid out again as they arrive.
    void continue_images(Tab& tab)
    {
        tab.images_owed = false;
        HistoryEntry const* const entry = tab.current();
        if (!entry || !tab.document)
            return;
        // Those that have come are this pass's: what is left is still coming.
        std::erase_if(tab.pictures_coming, [](std::shared_ptr<net::FetchTicket> const& ticket) { return ticket->done(); });
        tab.pictures_taken_at = std::chrono::steady_clock::now();
        layout::EmbeddedStates const embedded = tab.realm ? bindings::embedded_states(*tab.realm) : layout::EmbeddedStates {};
        bool more = false;
        bool took_some = false;
        {
            Stopwatch const collecting(profile.images_ms);
            layout::ImageMap fresh = collect_images(*tab.document, &entry->final_url, image_fetcher(tab), media_context(),
                tab.realm ? &embedded : nullptr, ImagePass { &tab.images, images_per_pass, &more, picture_arrived(tab), tab.pictures_ahead.get() });
            took_some = !fresh.empty();
            take_pictures(tab, fresh);
        }
        tab.images_owed = more;
        // Laid out again only when a picture came: a pass that found them
        // all still on their way changes nothing.
        if (took_some) {
            relayout(tab);
            dirty.covered();
        }
    }

    // Whether the fonts a page still owes are worth a pass now: all of
    // those on their way have come, or some have and the last pass was a
    // while ago — every pass lays the whole page out again, so they are
    // taken together where they arrive together.
    static bool fonts_ready(Tab const& tab)
    {
        if (!tab.fonts_owed)
            return false;
        bool const spaced = std::chrono::steady_clock::now() - tab.fonts_taken_at >= std::chrono::milliseconds(300);
        if (tab.fonts_coming.empty())
            return spaced;
        bool const all = std::all_of(tab.fonts_coming.begin(), tab.fonts_coming.end(),
            [](std::shared_ptr<net::FetchTicket> const& ticket) { return ticket->done(); });
        bool const any = std::any_of(tab.fonts_coming.begin(), tab.fonts_coming.end(),
            [](std::shared_ptr<net::FetchTicket> const& ticket) { return ticket->done(); });
        return all || (any && spaced);
    }

    // A font's fetcher that waits for nothing: a font asked for ahead and
    // still on its way is reported as such, and the tab is left owing it.
    css::SheetFetcher font_fetcher_now(Tab& tab, css::SheetFetcher const& fetch_font, bool& owed)
    {
        net::ContentSecurityPolicy const* const policy = tab.policy.get();
        bool const upgrades = policy && policy->upgrade_insecure_requests();
        std::string const container = tab.container;
        return [this, upgrades, container, &fetch_font, &owed](net::Url const& url, std::string_view nonce) -> std::optional<css::FetchedSheet> {
            if (loader.ahead_pending(upgrades ? net::upgraded_insecure(url) : url, net::ResourceKind::Font, container)) {
                owed = true;
                css::FetchedSheet waiting { {}, "" };
                waiting.pending = true;
                return waiting;
            }
            return fetch_font(url, nonce);
        };
    }

    // A font fetched on the page's behalf, under its policy, the once: what
    // came is kept for the page's later collections, and so is the fact
    // that nothing did.
    std::optional<css::FetchedSheet> fetch_font_bytes(Tab& tab, net::Url const& page_url, net::Url const& url,
        std::string_view nonce = {})
    {
        std::string const key = url.serialize(true);
        if (auto const held = tab.font_bytes.find(key); held != tab.font_bytes.end())
            return css::FetchedSheet { *held->second, "" };
        std::string const failure_key = "font " + url.serialize();
        if (tab.sheet_failures.contains(failure_key))
            return std::nullopt;
        net::ContentSecurityPolicy* const policy = tab.policy.get();
        net::RequestGuard const guard = policy ? policy->guard(net::ResourceKind::Font, std::string(nonce)) : net::RequestGuard {};
        net::FetchResult result = loader.load_subresource(url, page_url, referrer_for(&page_url, url),
            net::ResourceKind::Font, guard, tab.container);
        if (!result.response || result.response->status != 200) {
            tab.sheet_failures.insert(failure_key);
            return std::nullopt;
        }
        std::string const* header = net::find_header(result.response->headers, "content-type");
        auto bytes = std::make_shared<std::vector<std::uint8_t> const>(std::move(result.response->body));
        tab.font_bytes.emplace(key, bytes);
        return css::FetchedSheet { *bytes, header ? *header : "" };
    }

    // What a tab's waiting fonts ask through, made for the document the tab
    // shows: found again by that document when a font is asked for, since a
    // tab's place in the list is not its own for good.
    std::shared_ptr<text::PageFontLoader> const& font_loader_of(Tab& tab)
    {
        if (!tab.font_loader) {
            dom::Document const* const document = tab.document.get();
            tab.font_loader = std::make_shared<text::PageFontLoader>([this, document](text::PageFontWait const& wait) {
                Tab* const owner = tab_of(document);
                return owner ? load_font(*owner, wait) : text::PageFontLoad {};
            });
        }
        return tab.font_loader;
    }

    // A font the page declared, needed for the first time by its text: asked
    // for on a thread of the loader's, like everything the page fetches. One
    // the cache holds is here within the moment given and is in the text from
    // this layout on, so nothing is seen to swap; one that has to cross the
    // network is not waited for — the text takes the next face it has, and
    // the pass over the page's fonts (continue_fonts) lays the page out in
    // this one when it has come.
    text::PageFontLoad load_font(Tab& tab, text::PageFontWait const& wait)
    {
        text::PageFontLoad load;
        HistoryEntry const* const entry = tab.current();
        std::optional<net::Url> const url = wait.urls.empty() ? std::nullopt : net::parse_url(wait.urls.front());
        if (!entry || !url)
            return load;
        ++profile.fonts_asked;
        // Every collection from here on takes it as it has come, and its
        // fallbacks should this source fail.
        tab.fonts_asked.insert(wait.urls.front());
        net::Url const page_url = entry->final_url;
        // Held already: nothing is asked of the network for it again.
        if (tab.font_bytes.contains(url->serialize(true))) {
            if (std::optional<text::PageFontLoad> loaded = css::loaded_page_font(wait.urls.front(), fetch_font_bytes(tab, page_url, *url)))
                return std::move(*loaded);
        }
        if (std::shared_ptr<net::FetchTicket> ticket = ask_ahead(tab, page_url, *url, net::ResourceKind::Font, tab.policy.get())) {
            if (!ticket->done()) {
                auto const from = std::chrono::steady_clock::now();
                ticket->wait_for(std::max(2, tab.font_grace_ms));
                auto const waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count();
                tab.font_grace_ms = std::max(0, tab.font_grace_ms - static_cast<int>(waited));
            }
            if (!ticket->done()) {
                tab.fonts_coming.push_back(std::move(ticket));
                tab.fonts_owed = true;
                load.outcome = text::PageFontLoad::Outcome::Coming;
                return load;
            }
        }
        // Here — or not something asked for ahead at all: a local page's
        // file, a data: URL, a request the page's policy refuses — and taken
        // where it stands.
        if (std::optional<text::PageFontLoad> loaded = css::loaded_page_font(wait.urls.front(), fetch_font_bytes(tab, page_url, *url)))
            return std::move(*loaded);
        // The first source gave nothing: the others, where there are any,
        // are tried in order by the next pass, as a collection tries them.
        if (wait.urls.size() > 1) {
            tab.fonts_owed = true;
            load.outcome = text::PageFontLoad::Outcome::Coming;
        }
        return load;
    }

    // A page's fonts as its sheets declare them: with fonts on demand, the
    // ones its text has asked for taken as they have come and the rest left
    // waiting; without, every one fetched.
    std::vector<text::PageFont> collect_fonts(Tab& tab, css::SheetFetcher const& fetch_font, bool& owed)
    {
        if (!text::page_fonts_on_demand())
            return css::collect_page_fonts(tab.sheets, font_fetcher_now(tab, fetch_font, owed), media_context());
        return css::collect_page_fonts(tab.sheets, font_fetcher_now(tab, fetch_font, owed), media_context(), font_loader_of(tab),
            [&tab](std::string const& source) { return tab.fonts_asked.contains(source); });
    }

    // Every font a page's sheets name, fetched as the sheets are read: how a
    // page's fonts are had with fonts on demand switched off. They are asked
    // for together first — the same choosing with nothing fetched, told that
    // each face's first readable source arrived, so that a face's fallbacks
    // are not asked for as well — and the collecting then finds them
    // arriving together.
    void collect_every_font(Tab& tab, net::Url const& page_url, css::SheetFetcher const& fetch_font)
    {
        tab.fonts_coming.clear();
        {
            std::vector<net::Url> wanted;
            css::collect_page_fonts(tab.sheets,
                [&wanted](net::Url const& url, std::string_view) -> std::optional<css::FetchedSheet> {
                    wanted.push_back(url);
                    return css::FetchedSheet { std::vector<std::uint8_t> { 0 }, "" };
                },
                media_context());
            for (net::Url const& url : wanted) {
                if (std::shared_ptr<net::FetchTicket> ticket = ask_ahead(tab, page_url, url, net::ResourceKind::Font, tab.policy.get()))
                    tab.fonts_coming.push_back(std::move(ticket));
            }
        }
        // The page is not held for its fonts: what has come is taken,
        // the text is laid out in the fonts the machine has for the
        // rest, and laid out again in the page's own as they arrive
        // (the swap every engine shows). A moment is given first, so a
        // font the cache holds is in from the start and nothing swaps.
        {
            auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
            for (std::shared_ptr<net::FetchTicket> const& ticket : tab.fonts_coming) {
                auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
                if (left <= 0)
                    break;
                if (!ticket->done())
                    ticket->wait_for(static_cast<int>(left));
            }
        }
        bool owed = false;
        tab.fonts = css::collect_page_fonts(tab.sheets, font_fetcher_now(tab, fetch_font, owed), media_context());
        tab.fonts_owed = owed;
    }

    // How many of a page's fonts its text can be set in, with how many it
    // declares: what a pass over them compares to tell whether one came, or
    // turned out not to exist.
    static std::pair<std::size_t, std::size_t> fonts_standing(Tab const& tab)
    {
        std::size_t usable = 0;
        for (text::PageFont const& font : tab.fonts)
            usable += !font.waiting || font.waiting->came() ? 1 : 0;
        return { usable, tab.fonts.size() };
    }

    // The next pass over a page's fonts, for a page laid out before they
    // were all in: collected again from what has come, and the page laid
    // out in them.
    void continue_fonts(Tab& tab)
    {
        tab.fonts_owed = false;
        HistoryEntry const* const entry = tab.current();
        if (!entry || !tab.document)
            return;
        std::erase_if(tab.fonts_coming, [](std::shared_ptr<net::FetchTicket> const& ticket) { return ticket->done(); });
        tab.fonts_taken_at = std::chrono::steady_clock::now();
        net::Url const page_url = entry->final_url;
        css::SheetFetcher const fetch_font = [&](net::Url const& url, std::string_view nonce) -> std::optional<css::FetchedSheet> {
            return fetch_font_bytes(tab, page_url, url, nonce);
        };
        bool owed = false;
        std::pair<std::size_t, std::size_t> const had = fonts_standing(tab);
        {
            Stopwatch const fonting(profile.fonts_ms);
            tab.fonts = collect_fonts(tab, fetch_font, owed);
        }
        tab.fonts_owed = owed;
        // Laid out again only when a font came: a pass that found them all
        // still on their way changes nothing.
        if (fonts_standing(tab) != had) {
            // The ex and ch lengths are measured in these faces: the next
            // restyle computes everything.
            tab.document->mark_style_everything();
            relayout(tab);
            dirty.mark();
        }
    }

    // What the stylesheets are: the elements that carry them, so that a
    // script change elsewhere in the tree does not recompile every sheet.
    static std::string sheet_signature(dom::Node const& node)
    {
        std::string signature;
        if (node.is_element()) {
            auto const& element = static_cast<dom::Element const&>(node);
            if (element.is_html("style") || element.is_svg("style")) {
                signature += "s" + std::to_string(reinterpret_cast<std::uintptr_t>(&element)) + ":";
                for (dom::Node const* child : element.children()) {
                    if (child->is_text())
                        signature += std::to_string(static_cast<dom::Text const*>(child)->data.size()) + ",";
                }
                // Its type and media say whether it applies at all.
                for (char const* const name : { "type", "media" }) {
                    if (dom::Attr const* attribute = element.find_attribute(name))
                        signature += std::string(name) + "=" + attribute->value + ";";
                }
            } else if (element.is_html("link")) {
                signature += "l" + std::to_string(reinterpret_cast<std::uintptr_t>(&element)) + ":";
                if (dom::Attr const* href = element.find_attribute("href"))
                    signature += href->value;
                if (dom::Attr const* rel = element.find_attribute("rel"))
                    signature += rel->value;
                if (dom::Attr const* media = element.find_attribute("media"))
                    signature += media->value;
                if (dom::Attr const* type = element.find_attribute("type"))
                    signature += "|" + type->value;
                signature += ";";
            }
        }
        for (dom::Node const* child : node.children())
            signature += sheet_signature(*child);
        return signature;
    }

    // What an <img> names now, as the image passes choose it for this
    // viewport: the key its picture is kept under, empty when it names none.
    std::string image_source_key(dom::Element const& image, net::Url const& base)
    {
        std::optional<ImageSource> const source = select_image_source(image, &base, media_context());
        return source ? source->url.serialize(true) : std::string();
    }

    std::optional<net::Url> image_base(Tab const& tab)
    {
        HistoryEntry const* const entry = tab.current();
        if (!entry || !tab.document)
            return std::nullopt;
        return html::document_base_url(*tab.document, entry->final_url);
    }

    // The pictures a pass took: kept for layout, and for each <img> its
    // source noted and its document told — the element's load or error
    // event, in a task of the page's loop.
    void take_pictures(Tab& tab, layout::ImageMap& fresh)
    {
        std::optional<net::Url> const base = image_base(tab);
        for (auto& [element, image] : fresh) {
            bool const available = image.bitmap != nullptr;
            tab.images[element] = std::move(image);
            if (!base || !element->is_html("img"))
                continue;
            tab.image_sources[element] = image_source_key(*element, *base);
            if (tab.realm)
                tab.realm->resource_settled(*element, available);
        }
    }

    // An <img> in the tree whose source changed since its picture was had
    // (a script set a new src): its entry goes, and the next pass fetches
    // what it names now. Only elements in the tree are asked, so no entry
    // of an element that has gone is ever read through.
    void forget_changed_pictures(Tab& tab)
    {
        if (tab.image_sources.empty() || !tab.document)
            return;
        std::optional<net::Url> const base = image_base(tab);
        if (!base)
            return;
        auto const visit = [&](auto const& self, dom::Node const& node) -> void {
            if (node.is_element()) {
                auto const& element = static_cast<dom::Element const&>(node);
                if (element.is_html("img")) {
                    if (auto const it = tab.image_sources.find(&element);
                        it != tab.image_sources.end() && it->second != image_source_key(element, *base)) {
                        tab.images.erase(&element);
                        tab.image_sources.erase(it);
                    }
                }
                if (dom::ShadowRoot const* const shadow = element.shadow_root())
                    self(self, *shadow);
            }
            for (dom::Node const* child : node.children())
                self(self, *child);
        };
        visit(visit, *tab.document);
    }

    // Where an <img>'s picture stands, for `complete`: had or broken once
    // its source's pass took it, on its way while it names a source not
    // taken yet. An element out of the tree is not fetched here, and counts
    // as naming none.
    bindings::ImageState image_state(Tab const& tab, dom::Element const& image)
    {
        if (!tab.document || &image.root() != tab.document.get())
            return bindings::ImageState::None;
        std::optional<net::Url> const base = image_base(tab);
        if (!base)
            return bindings::ImageState::None;
        std::string const source = image_source_key(image, *base);
        if (source.empty())
            return bindings::ImageState::None;
        auto const had = tab.images.find(&image);
        auto const noted = tab.image_sources.find(&image);
        if (had != tab.images.end() && noted != tab.image_sources.end() && noted->second == source)
            return had->second.bitmap ? bindings::ImageState::Available : bindings::ImageState::Broken;
        return bindings::ImageState::Pending;
    }

    static bool has_unfetched_image(dom::Node const& node, layout::ImageMap const& images)
    {
        if (node.is_element()) {
            auto const& element = static_cast<dom::Element const&>(node);
            if (element.is_html("img") && !images.contains(&element))
                return true;
            // An inline SVG's <image> that names a resource is fetched too.
            if (element.is_svg("image") && !images.contains(&element)) {
                for (dom::Attr const& attribute : element.attributes()) {
                    if (attribute.local_name == "href" && !attribute.value.empty() && !attribute.value.starts_with("data:"))
                        return true;
                }
            }
            if (dom::ShadowRoot const* const shadow = element.shadow_root(); shadow != nullptr && has_unfetched_image(*shadow, images))
                return true;
        }
        for (dom::Node const* child : node.children()) {
            if (has_unfetched_image(*child, images))
                return true;
        }
        return false;
    }

    // The page's hooks: what its scripts ask of the shell. Each keeps the
    // document, never the Tab, and looks the tab up when called.
    std::unique_ptr<bindings::Realm> make_realm(Tab& tab, net::Url const& url)
    {
        dom::Document* const document = tab.document.get();
        net::Url const page_url = url;
        std::string const container = tab.container;
        bindings::HostHooks hooks;
        hooks.policy = tab.policy.get();
        if (tab.policy)
            hooks.cross_origin_isolated = net::cross_origin_isolated(tab.policy->opener_policy(), tab.policy->embedder_policy(), tab.policy->document_url());
        hooks.fetch_script = [this, page_url, container](net::Url const& target, net::RequestGuard const& guard) -> std::optional<std::string> {
            net::FetchResult result = loader.load_subresource(target, page_url, referrer_for(&page_url, target),
                net::ResourceKind::Script, guard, container);
            if (!result.response || result.response->status != 200)
                return std::nullopt;
            return std::string(result.response->body.begin(), result.response->body.end());
        };
        hooks.fetch_resource = [this, page_url, container](net::Url const& target, net::ResourceRequest const& request,
                                   net::RequestGuard const& guard) {
            return loader.load_resource(target, page_url, referrer_for(&page_url, target), request, guard, container);
        };
        hooks.prefetch_script = [this, page_url, container](net::Url const& target) {
            loader.prefetch(target, page_url, referrer_for(&page_url, target), net::ResourceKind::Script, container);
        };
        hooks.open_websocket = [this, page_url, container](net::WebSocket::Request request, net::WebSocket::Events events,
                                   net::RequestGuard const& guard, std::string& refused) {
            return loader.open_websocket(std::move(request), std::move(events), page_url, guard, refused, container);
        };
        // A worker of the page's, on a thread of its own: the loader alone,
        // which is safe there and outlives the threads — nothing of the tab.
        hooks.worker_threads = worker_threads;
        hooks.storage_partition = container;
        hooks.worker_fetch = [loader = &loader, page_url, container](net::Url const& target, net::ResourceRequest const& request,
                                 net::RequestGuard const& guard) {
            return loader->load_resource(target, page_url, referrer_for(&page_url, target), request, guard, container);
        };
        // A media element's file, in parts on the loader's threads (the
        // loader outlives every page; the element's own token says whether
        // what comes back still has a taker).
        hooks.fetch_in_background = [loader = &loader, page_url, container](net::Url const& target, net::ResourceRequest const& request,
                                        net::RequestGuard const& guard, std::function<void(net::FetchResult const&)> done) {
            return loader->load_resource_in_background(target, page_url, referrer_for(&page_url, target), request, guard, container,
                std::move(done));
        };
        hooks.local_storage = [this, container](std::string const& origin) { return storage_area(container, origin); };
        hooks.session_storage = [areas = tab.session_storage](std::string const& origin) { return &(*areas)[origin]; };
        hooks.indexed_db = [this, container](std::string const& origin) { return indexed_db_storage(container, origin); };
        hooks.now = [this] { return script_now(); };
        if (HistoryEntry* const shown = tab.current(); shown && shown->navigation_started > 0) {
            hooks.time_origin = shown->navigation_started;
            shown->navigation_started = 0;
        }
        hooks.should_stop = [this] {
            // (And at once in an engine that has been told to end.)
            return (engine_self && engine_self->stopping.load(std::memory_order_relaxed))
                || std::chrono::steady_clock::now() - script_started > std::chrono::seconds(10);
        };
        hooks.js_heap_limit = js_heap_limit;
        // A page on a thread of its own has its videos shown by a compositor
        // on another (ui/PageCompositor.h): their pictures do not wait for
        // the page's scripts.
        hooks.video_layers = engine_self != nullptr && engine_self->threaded && video_layers;
        hooks.open_video = video_opener;
        // A page over its heap's ceiling: the reader is told where the
        // shell says things, and the words stay until something else is said.
        hooks.out_of_memory = [this, document] {
            if (Tab* const owner = tab_of(document)) {
                owner->status = "This page ran out of memory: its scripts were stopped";
                dirty.mark();
            }
        };
        // The page gave itself another address without loading anything
        // (history.pushState, replaceState): the entry in front takes it, or
        // a new one does and what was ahead of it goes — and the address
        // field follows, so what the reader copies is where they are.
        hooks.history_changed = [this, document](net::Url const& now_at, bool push) {
            Tab* const owner = tab_of(document);
            HistoryEntry* const entry = owner ? owner->current() : nullptr;
            if (!entry)
                return;
            if (push) {
                entry->scroll_y = owner->scroll_y;
                HistoryEntry next = *entry;
                next.url = now_at;
                next.final_url = now_at;
                next.pushed = true;
                owner->history.resize(owner->index + 1);
                owner->history.push_back(std::move(next));
                owner->index = owner->history.size() - 1;
            } else {
                entry->url = now_at;
                entry->final_url = now_at;
            }
            if (owner == active_tab())
                sync_address();
            dirty.mark();
        };
        // An element of a frame's document is measured in that document,
        // from the frame's own viewport: a frame's hooks are the page's.
        hooks.layout_box = [this, document](dom::Element const& element) -> std::optional<bindings::LayoutBox> {
            Tab* const owner = tab_of(document);
            if (!owner)
                return std::nullopt;
            ensure_fresh(*owner);
            FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, element.document()));
            std::optional<bindings::LayoutBox> box = bindings::find_element_box(
                view ? view->layout.root : owner->layout.root, element, view ? view->styles : owner->styles);
            if (box && scale != 1) {
                box->x = static_cast<float>(to_css_px(box->x));
                box->y = static_cast<float>(to_css_px(box->y));
                box->width = static_cast<float>(to_css_px(box->width));
                box->height = static_cast<float>(to_css_px(box->height));
                for (float* const edge : { &box->padding_top, &box->padding_right, &box->padding_bottom, &box->padding_left })
                    *edge = static_cast<float>(to_css_px(*edge));
                if (box->seen) {
                    for (float& part : *box->seen)
                        part = static_cast<float>(to_css_px(part));
                }
            }
            return box;
        };
        hooks.layout_boxes = [this, document](std::vector<dom::Element const*> const& elements)
            -> std::unordered_map<dom::Element const*, bindings::LayoutBox> {
            Tab* const owner = tab_of(document);
            if (!owner)
                return {};
            ensure_fresh(*owner);
            FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, *document));
            std::unordered_map<dom::Element const*, bindings::LayoutBox> boxes = bindings::find_element_boxes(
                view ? view->layout.root : owner->layout.root, elements, view ? view->styles : owner->styles);
            if (scale != 1) {
                for (auto& [element, box] : boxes) {
                    box.x = static_cast<float>(to_css_px(box.x));
                    box.y = static_cast<float>(to_css_px(box.y));
                    box.width = static_cast<float>(to_css_px(box.width));
                    box.height = static_cast<float>(to_css_px(box.height));
                    for (float* const edge : { &box.padding_top, &box.padding_right, &box.padding_bottom, &box.padding_left })
                        *edge = static_cast<float>(to_css_px(*edge));
                    if (box.seen) {
                        for (float& part : *box.seen)
                            part = static_cast<float>(to_css_px(part));
                    }
                }
            }
            return boxes;
        };
        hooks.text_boxes = [this, document](dom::Node const& text, std::uint32_t from, std::uint32_t to) -> std::vector<bindings::LayoutBox> {
            Tab* const owner = tab_of(document);
            if (!owner)
                return {};
            ensure_fresh(*owner);
            FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, text.document()));
            std::vector<bindings::LayoutBox> boxes = bindings::find_text_boxes(view ? view->layout.root : owner->layout.root, text, from, to);
            if (scale != 1) {
                for (bindings::LayoutBox& box : boxes) {
                    box.x = static_cast<float>(to_css_px(box.x));
                    box.y = static_cast<float>(to_css_px(box.y));
                    box.width = static_cast<float>(to_css_px(box.width));
                    box.height = static_cast<float>(to_css_px(box.height));
                    if (box.seen) {
                        for (float& part : *box.seen)
                            part = static_cast<float>(to_css_px(part));
                    }
                }
            }
            return boxes;
        };
        hooks.computed_style = [this, document](dom::Element const& element) -> css::ComputedStyle const* {
            Tab* const owner = tab_of(document);
            if (!owner)
                return nullptr;
            ensure_fresh(*owner);
            FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, element.document()));
            css::StyleMap const& styles = view ? view->styles : owner->styles;
            auto const it = styles.find(&element);
            return it == styles.end() ? nullptr : &it->second;
        };
        hooks.computed_pseudo_style = [this, document](dom::Element const& element, std::string_view pseudo) -> std::optional<css::ComputedStyle> {
            Tab* const owner = tab_of(document);
            if (!owner)
                return std::nullopt;
            ensure_fresh(*owner);
            FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, element.document()));
            css::StyleSet const* const set = view ? view->style_set.get() : (owner->style_set ? &*owner->style_set : nullptr);
            if (!set)
                return std::nullopt;
            return css::resolve_pseudo_style(element, *set, view ? view->styles : owner->styles, pseudo);
        };
        hooks.layout_pseudo_box = [this, document](dom::Element const& element, std::string_view pseudo) -> std::optional<bindings::LayoutBox> {
            Tab* const owner = tab_of(document);
            if (!owner || (pseudo != "before" && pseudo != "after"))
                return std::nullopt;
            ensure_fresh(*owner);
            FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, element.document()));
            std::optional<bindings::LayoutBox> box = bindings::find_generated_box(
                view ? view->layout.root : owner->layout.root, element, view ? view->styles : owner->styles, pseudo == "before");
            if (box && scale != 1) {
                box->x = static_cast<float>(to_css_px(box->x));
                box->y = static_cast<float>(to_css_px(box->y));
                box->width = static_cast<float>(to_css_px(box->width));
                box->height = static_cast<float>(to_css_px(box->height));
            }
            return box;
        };
        // elementFromPoint: the point on the document's own viewport — the page's,
        // or a frame's inside its cell — scrolled, in device px, through the
        // same lookup a click takes.
        hooks.element_from_point = [this, document](float x, float y) -> dom::Element const* {
            Tab* const owner = tab_of(document);
            if (!owner)
                return nullptr;
            ensure_fresh(*owner);
            float const px = static_cast<float>(x) * scale;
            FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, *document));
            if (view)
                return target_at(view->layout.root, px, static_cast<float>(y) * scale + static_cast<float>(view->scroll_y), view->styles);
            return target_at(owner->layout.root, px, static_cast<float>(y) * scale + static_cast<float>(owner->scroll_y), owner->styles);
        };
        hooks.navigate = [this, document](net::Url const& target) {
            if (Tab* const owner = tab_of(document))
                queue(index_of(*owner), target, Mode::Push);
        };
        // A move to a fragment of the page's own document, which the page has
        // made already: a history entry of its own, the address, the scroll.
        hooks.navigated_to_fragment = [this, document](net::Url const& target) {
            Tab* const owner = tab_of(document);
            if (!owner || owner->document.get() != document)
                return;
            HistoryEntry const* const current = owner->current();
            if (!current)
                return;
            HistoryEntry copy = *current;
            copy.url = target;
            copy.final_url = target;
            copy.scroll_y = 0;
            owner->history.resize(owner->index + 1);
            owner->history.push_back(std::move(copy));
            owner->index = owner->history.size() - 1;
            if (target.fragment)
                scroll_to_fragment(*owner, *target.fragment);
            if (owner == active_tab())
                sync_address();
            dirty.mark();
        };
        // A window the page opens: a new tab in the page's container, with
        // no history behind it and so no referrer and no opener, only while
        // the reader's last click or key is fresh — opened on the next tick,
        // never in the middle of the script asking.
        hooks.open_window = [this, document](net::Url const& target, bool, std::shared_ptr<bindings::OpenerLink> link) {
            if (Tab* const owner = tab_of(document)) {
                // This tab's later documents are the opener's side too.
                if (link)
                    owner->opened_links.push_back(link);
                pending_windows.push_back(PendingWindow { owner->container, target, index_of(*owner), true, std::move(link) });
            }
        };
        hooks.opener = tab.opener_link;
        hooks.opened = tab.opened_links;
        // window.close() of a window a script opened, and focus(): the tab
        // is closed (on the next tick: never under the script asking) or
        // brought to the front, by the shell that keeps the tabs.
        hooks.close_window = [this, document] {
            if (engine_self) {
                ask_shell([](Impl& shell, std::size_t index) { shell.close_tab(index); });
                return;
            }
            pending_closes.push_back(document);
        };
        hooks.focus_window = [this, document] {
            if (engine_self) {
                ask_shell([](Impl& shell, std::size_t index) { shell.select_tab(index); });
                return;
            }
            if (Tab const* const owner = tab_of(document))
                select_tab(index_of(*owner));
        };
        // The reader's act is this document's (HTML §6.4.2: a new document
        // starts with none): a click on the page before, the one that led
        // here, does not let this one open a window or ask a question as it
        // loads.
        hooks.user_activation = [this, made = std::chrono::steady_clock::now()] {
            return std::chrono::steady_clock::now() < activation_until && activation_until - activation_lasts >= made;
        };
        hooks.write_clipboard = [this](bindings::ClipboardItems const& items) {
            write_clipboard_content(platform::ClipboardContent { items.text, items.html, items.png });
        };
        hooks.copy_selection = [this, document](bool cut) {
            Tab* const owner = tab_of(document);
            if (!owner || owner != active_tab())
                return false;
            // What the script selected a moment ago is what is copied.
            pull_selection(*owner);
            std::uint64_t const before = clipboard_writes;
            if (cut && tab_with_focused_control())
                cut_in_control();
            else
                copy_selection();
            return clipboard_writes != before;
        };
        // Notifications: the site is the document's, fixed when it was made.
        std::string const site = notification_site(page_url);
        hooks.notification_permission = [this, site] { return notification_state(site); };
        hooks.ask_notification_permission = [this, document, site] { ask_about_notifications(document, site); };
        hooks.show_notification = [this, document, site](bindings::NotificationRequest const& request) {
            return show_notice(document, site, request);
        };
        hooks.close_notification = [this, document](std::uint64_t id) { close_notice(document, id); };
        // Web Authentication: the ceremony runs on the requests of the shell
        // that keeps the chrome, its sheet over this tab; the page's realm
        // ending cancels it through the second hook. A document has the
        // reader's focus while its tab is the one in front of the window
        // that has the keyboard.
        {
            std::shared_ptr<SecurityKeyRequests> const keys = engine_self ? engine_self->shell->security_keys : security_keys;
            void const* const owner = engine_self ? static_cast<void const*>(engine_self) : static_cast<void const*>(document);
            hooks.security_key_ceremony = [keys, owner](bindings::HostHooks::SecurityKeyAsk const& ask, auth::Request const& request,
                                              std::function<void(auth::Outcome)> done) { return keys->start(owner, ask, request, std::move(done)); };
            hooks.cancel_security_key_ceremony = [keys](std::uint64_t id, bool by_page) { keys->cancel(id, by_page); };
            hooks.document_focused = [this, document] { return window_active && page_shown && tab_of(document) == active_tab(); };
        }
        // A page's element going full screen: only the page in front, and
        // only its own document (a frame is refused before it asks). The
        // page gets the whole window — the chrome is put away — and the
        // window asks for the whole screen; leaving brings both back.
        hooks.request_fullscreen = [this, document](bool enter) {
            Tab const* const owner = tab_of(document);
            if (!owner || owner != shown_tab())
                return false;
            bool turned = false;
            if (enter) {
                fullscreen_document = document;
                turned = true;
            } else if (fullscreen_document == document) {
                fullscreen_document = nullptr;
                turned = true;
            }
            if (turned) {
                // A page on a thread of its own tells the shell now, not when
                // its turn ends: the page's own answer to the change may hold
                // that turn for a while, and the window should not wait on it.
                if (engine_self && engine_self->threaded) {
                    {
                        std::lock_guard<std::mutex> const lock(engine_self->mutex);
                        engine_self->fullscreen_now = enter;
                    }
                    if (engine_self->wake_shell)
                        engine_self->wake_shell();
                } else {
                    window_request = enter ? Browser::WindowRequest::EnterFullscreen : Browser::WindowRequest::ExitFullscreen;
                }
            }
            dirty.mark();
            return true;
        };
        hooks.scroll_to = [this, document](dom::Document const& from, int, int y) {
            Tab* const owner = tab_of(document);
            if (!owner)
                return;
            ensure_fresh(*owner);
            if (dom::Element const* const frame_container = frame_holding_in(owner->frames, from)) {
                scroll_frame_to(*owner, frames_to(*owner, frame_container), to_device_px(y));
                return;
            }
            set_scroll(*owner, to_device_px(y));
        };
        // The boxes that scroll, as a script reads and moves them: the page's
        // own; a frame's are read but not yet moved from here.
        hooks.element_scroll = [this, document](dom::Element const& element) -> std::optional<bindings::ElementScroll> {
            Tab* const owner = tab_of(document);
            if (!owner)
                return std::nullopt;
            ensure_fresh(*owner);
            FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, element.document()));
            layout::Fragment const* const box = bindings::find_element_fragment(view ? view->layout.root : owner->layout.root, element);
            if (box == nullptr)
                return std::nullopt;
            bindings::ElementScroll at = bindings::scroll_of_box(*box, view ? &view->scrolls : &owner->scrolls);
            at.x = static_cast<float>(to_css_px(at.x));
            at.y = static_cast<float>(to_css_px(at.y));
            at.range_x = static_cast<float>(to_css_px(at.range_x));
            at.range_y = static_cast<float>(to_css_px(at.range_y));
            return at;
        };
        hooks.scroll_element = [this, document](dom::Element const& element, float x, float y) {
            Tab* const owner = tab_of(document);
            if (!owner || &element.document() != owner->document.get())
                return;
            ensure_fresh(*owner);
            if (layout::Fragment const* const box = bindings::find_element_fragment(owner->layout.root, element))
                scroll_box_to(*owner, *box, layout::ScrollOffset { static_cast<float>(to_device_px(static_cast<double>(x))), static_cast<float>(to_device_px(static_cast<double>(y))) });
        };
        hooks.scroll_position = [this, document](dom::Document const& from) -> std::pair<int, int> {
            Tab* const owner = tab_of(document);
            if (!owner)
                return { 0, 0 };
            if (FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, from)))
                return { 0, static_cast<int>(std::lround(to_css_px(static_cast<float>(view->scroll_y)))) };
            return { 0, static_cast<int>(std::lround(to_css_px(static_cast<float>(owner->scroll_y)))) };
        };
        hooks.cookie_get = [this, page_url, container] { return loader.cookies_for(page_url, container); };
        hooks.cookie_set = [this, page_url, container](std::string_view line) { loader.set_cookie(page_url, line, container); };
        hooks.control_value = [this, document](dom::Element const& element) -> std::optional<std::string> {
            Tab* const owner = tab_of(document);
            if (!owner)
                return std::nullopt;
            auto const it = owner->controls.states.find(&element);
            if (it == owner->controls.states.end())
                return std::nullopt;
            return it->second.value;
        };
        hooks.set_control_value = [this, document](dom::Element const& element, std::string_view value) {
            if (Tab* const owner = tab_of(document)) {
                // A value set by script: the reader's history of edits is
                // let go, as every engine lets it go (the selection is the
                // realm's to move).
                layout::ControlState& state = state_of(*owner, element);
                state.value = std::string(value);
                state.undo.clear();
                state.redo.clear();
                state.coalescing.clear();
            }
        };
        hooks.control_files = [this, document](dom::Element const& element)
            -> std::optional<std::pair<std::vector<dom::forms::ChosenFile>, std::uint64_t>> {
            Tab* const owner = tab_of(document);
            if (!owner)
                return std::nullopt;
            auto const it = owner->controls.states.find(&element);
            if (it == owner->controls.states.end())
                return std::pair<std::vector<dom::forms::ChosenFile>, std::uint64_t> {};
            return std::pair { it->second.files, it->second.files_version };
        };
        hooks.set_control_files = [this, document](dom::Element const& element, std::vector<dom::forms::ChosenFile> files) {
            if (Tab* const owner = tab_of(document)) {
                layout::ControlState& state = state_of(*owner, element);
                state.files = std::move(files);
                ++state.files_version;
                restyle_control(element);
                relayout(*owner);
                dirty.mark();
            }
        };
        hooks.choose_files = [this, document](dom::Element& element) {
            if (Tab* const owner = tab_of(document))
                choose_files(*owner, element);
        };
        hooks.control_selection = [this, document](dom::Element const& element) -> std::optional<dom::forms::TextSelection> {
            Tab* const owner = tab_of(document);
            if (!owner)
                return std::nullopt;
            auto const it = owner->controls.states.find(&element);
            if (it == owner->controls.states.end())
                return std::nullopt;
            return it->second.selection;
        };
        hooks.set_control_selection = [this, document](dom::Element const& element, dom::forms::TextSelection const& selection) {
            if (Tab* const owner = tab_of(document)) {
                layout::ControlState& state = state_of(*owner, element);
                state.selection = selection;
                state.coalescing.clear();
                state.goal_x.reset();
            }
        };
        hooks.control_checked = [this, document](dom::Element const& element) -> std::optional<bool> {
            Tab* const owner = tab_of(document);
            if (!owner)
                return std::nullopt;
            auto const it = owner->controls.states.find(&element);
            if (it == owner->controls.states.end())
                return std::nullopt;
            return it->second.checked;
        };
        hooks.set_control_checked = [this, document](dom::Element const& element, bool checked) {
            if (Tab* const owner = tab_of(document))
                state_of(*owner, element).checked = checked;
        };
        hooks.focus = [this, document](dom::Element const* element) {
            if (Tab* const owner = tab_of(document)) {
                // element.focus(): the selection the control had stays
                // (Blink's restore-on-focus), the caret at the start of one
                // nothing has selected in. What the reader typed in the
                // control the script takes the focus from is committed.
                if (owner->controls.edited && owner->controls.edited != element)
                    commit_text_change(*owner);
                // blur() and the focus fixup leave Tab to go on from where
                // the focus was, as both engines do.
                if (element)
                    owner->focus_start = nullptr;
                else if (owner->controls.focused && owner->controls.focused->is_connected())
                    owner->focus_start = owner->controls.focused;
                owner->controls.focused = element;
            }
        };
        hooks.focused = [this, document]() -> dom::Element const* {
            Tab* const owner = tab_of(document);
            return owner ? owner->controls.focused : nullptr;
        };
        hooks.documents_closing = [this, document](dom::Element const& closing_frame, std::vector<dom::Document const*> const& closing_documents) {
            if (Tab* const owner = tab_of(document))
                forget_documents(*owner, closing_frame, closing_documents);
        };
        hooks.image_size = [this, document](dom::Element const& element) -> std::optional<std::pair<int, int>> {
            Tab* const owner = tab_of(document);
            if (!owner)
                return std::nullopt;
            auto const it = owner->images.find(&element);
            if (it == owner->images.end() || !it->second.bitmap)
                return std::nullopt;
            // The picture's density is per device px; naturalWidth is CSS px.
            float const density = (it->second.density > 0 ? it->second.density : 1.0f) * scale;
            return std::pair<int, int> { static_cast<int>(std::lround(static_cast<float>(it->second.bitmap->width()) / density)),
                static_cast<int>(std::lround(static_cast<float>(it->second.bitmap->height()) / density)) };
        };
        hooks.image_state = [this, document](dom::Element const& element) -> bindings::ImageState {
            Tab* const owner = tab_of(document);
            return owner ? image_state(*owner, element) : bindings::ImageState::None;
        };
        // A canvas's text is shaped in the page's own fonts, whichever tab
        // the process laid out last.
        hooks.with_fonts = [this, document](std::function<void()> const& use) {
            Tab* const owner = tab_of(document);
            if (!owner) {
                use();
                return;
            }
            std::vector<text::FontManager::PageFace> const before = text::FontManager::instance().page_faces();
            text::FontManager::instance().set_page_fonts(owner->fonts);
            use();
            text::FontManager::instance().restore_page_faces(before);
        };
        // The decoded picture the page shows, for a canvas that draws it:
        // the one the tab fetched, not a second fetch, with where its bytes
        // came from after its redirects. A source the network did not give
        // (a data: URL) is its own origin; one fetched but not noted is
        // left unknown, which the canvas counts as another origin's.
        hooks.image_picture = [this, document](dom::Element const& element) -> bindings::HostPicture {
            bindings::HostPicture picture;
            Tab* const owner = tab_of(document);
            if (!owner || image_state(*owner, element) != bindings::ImageState::Available)
                return picture;
            auto const it = owner->images.find(&element);
            if (it == owner->images.end())
                return picture;
            picture.bitmap = it->second.bitmap;
            std::optional<net::Url> const base = image_base(*owner);
            std::string const source = base ? image_source_key(element, *base) : std::string();
            if (auto const noted = owner->picture_origins->find(source); noted != owner->picture_origins->end()) {
                picture.from = noted->second.from;
                picture.allow_origin = noted->second.allow_origin;
                picture.allow_credentials = noted->second.allow_credentials;
            } else if (std::optional<net::Url> const named = net::parse_url(source);
                       named && named->scheme != "http" && named->scheme != "https") {
                picture.from = *named;
            }
            return picture;
        };
        hooks.image_decodes = [](std::vector<std::uint8_t> const& bytes) { return decode_image_bytes(bytes).has_value(); };
        hooks.submit_form = [this, document](dom::Element const& form, dom::Element const* submitter) {
            Tab* const owner = tab_of(document);
            HistoryEntry const* const entry = owner ? owner->current() : nullptr;
            if (!owner || !entry)
                return;
            // A form in a frame's document submits against that document's
            // URL, and lands in the frame.
            FrameView const* const view = view_of(*owner, frame_holding_in(owner->frames, form.document()));
            submit_form(*owner, form, submitter ? submitter : default_submitter(form), view, *entry);
        };
        hooks.console = [this, document](std::string_view level, std::string_view message) {
            std::string const line = std::string(level) + ": " + std::string(message);
            if (Tab* const owner = tab_of(document)) {
                if (owner->console.size() >= 500)
                    owner->console.erase(owner->console.begin());
                owner->console.push_back(line);
            }
            if (level == "error")
                std::fprintf(stderr, "[page] %s\n", line.c_str());
        };
        css::MediaContext const media = media_context();
        hooks.viewport_width = static_cast<float>(to_css_px(media.width));
        hooks.viewport_height = static_cast<float>(to_css_px(media.height));
        hooks.device_scale = scale;
        hooks.user_agent = std::string(net::user_agent());
        // A frame's document gets a realm of its own, fetched through the tab
        // that shows the page, by the framing rules its frames are drawn by.
        hooks.frame_document = [this, document](dom::Element const& iframe, net::Url const& base,
                                   net::ContentSecurityPolicy* policy, std::vector<bindings::FrameAncestor> const& ancestors,
                                   std::optional<net::Url> const& target) -> std::optional<bindings::FrameDocument> {
            Tab* const owner = tab_of(document);
            if (!owner)
                return std::nullopt;
            return frame_document_for(iframe, base, policy, ancestors, target, frame_fetcher(*owner));
        };
        auto realm = std::make_unique<bindings::Realm>(*document, url, std::move(hooks));
        realm->trace_if_asked();
        // What other threads hand this page (a media file's parts, a
        // worker's words) wakes its loop through the worker threads' wake.
        // Without them, a page on a thread of its own is woken by poking
        // its engine: a message from a window it opened comes that way.
        if (worker_threads != nullptr) {
            realm->set_wake_loop([threads = worker_threads] { threads->wake(); });
        } else if (!engine_weak.expired()) {
            realm->set_wake_loop([weak = engine_weak] {
                if (std::shared_ptr<Engine> const engine = weak.lock()) {
                    {
                        std::lock_guard<std::mutex> const lock(engine->mutex);
                        engine->poked = true;
                    }
                    engine->wake.notify_one();
                }
            });
        }
        // The scripts asked for ahead of this document are parsed for this
        // page's heap; one an earlier page holds already (a load that began
        // no navigation of the network's) gives way to a fresh one.
        if (!tab.scripts_ahead || !realm->interpreter().set_script_preparer(tab.scripts_ahead)) {
            tab.scripts_ahead = std::make_shared<js::ScriptPreparer>();
            realm->interpreter().set_script_preparer(tab.scripts_ahead);
        }
        // SASHFOLD_PRELUDE=<file.js>: a script run in each page's realm before
        // the page's own, as a DevTools client adds one to every new document:
        // the instrument that puts the same marks on the same clock here and
        // in another browser.
        if (char const* const prelude = std::getenv("SASHFOLD_PRELUDE"); prelude != nullptr && prelude[0] != '\0') {
            std::ifstream file(prelude, std::ios::binary);
            std::string const source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            if (!source.empty())
                realm->run(source, "sashfold-prelude");
        }
        return realm;
    }

    // Styles, pictures and layout from the document as it stands: after
    // the parse, and again whenever its scripts changed something.
    void refresh_page(Tab& tab)
    {
        HistoryEntry* const entry = tab.current();
        if (!entry || !tab.document)
            return;
        // The page's stylesheets come through the loader with the page as
        // first party and the usual referrer policy; a sheet that fails to
        // load is simply absent.
        net::Url const& page_url = entry->final_url;
        net::ContentSecurityPolicy* const policy = tab.policy.get();
        auto const fetch_kind = [&](net::ResourceKind kind) {
            return [&, kind](net::Url const& url, std::string_view nonce) -> std::optional<css::FetchedSheet> {
                std::string const key = url.serialize();
                std::string const failure_key = (kind == net::ResourceKind::Font ? "font " : "sheet ") + key;
                if (tab.sheet_failures.contains(failure_key))
                    return std::nullopt;
                net::RequestGuard const guard = policy ? policy->guard(kind, std::string(nonce)) : net::RequestGuard {};
                net::FetchResult result
                    = loader.load_subresource(url, page_url, referrer_for(&page_url, url), kind, guard, tab.container);
                if (!result.response || result.response->status != 200) {
                    tab.sheet_failures.insert(failure_key);
                    return std::nullopt;
                }
                std::string const* header = net::find_header(result.response->headers, "content-type");
                if (kind != net::ResourceKind::Stylesheet)
                    return css::FetchedSheet { std::move(result.response->body), header ? *header : "" };
                // A sheet's bytes are decoded into text once: a page's
                // sheets are collected again whenever a script adds one,
                // and the bytes come back from the cache as they were. The
                // bytes are hashed eight at a time, which is cheap beside
                // decoding them, and the size guards the hash.
                std::vector<std::uint8_t> const& bytes = result.response->body;
                std::uint64_t hash = 1469598103934665603u;
                std::size_t i = 0;
                for (; i + 8 <= bytes.size(); i += 8) {
                    std::uint64_t word = 0;
                    std::memcpy(&word, bytes.data() + i, 8);
                    hash = (hash ^ word) * 1099511628211u;
                }
                for (; i < bytes.size(); ++i)
                    hash = (hash ^ bytes[i]) * 1099511628211u;
                std::string const type = header ? *header : "";
                auto const kept = tab.sheet_texts.find(key);
                if (kept != tab.sheet_texts.end() && kept->second.size == bytes.size() && kept->second.hash == hash)
                    return css::FetchedSheet { {}, type, kept->second.text };
                ++profile.sheet_decodes;
                auto text = std::make_shared<std::string const>(css::decode_stylesheet(bytes, type));
                tab.sheet_texts[key] = Tab::KeptSheetText { bytes.size(), hash, text };
                return css::FetchedSheet { {}, type, std::move(text) };
            };
        };
        auto const fetch_sheet = fetch_kind(net::ResourceKind::Stylesheet);
        auto const fetch_font = fetch_kind(net::ResourceKind::Font);
        // SASHFOLD_TRACE_REFRESH=1: what each refresh of the page spent where.
        static bool const refresh_traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_REFRESH"); return asked && *asked == '1'; }();
        using refresh_clock = std::chrono::steady_clock;
        refresh_clock::time_point mark = refresh_clock::now();
        std::string refresh_line;
        auto const lap = [&](char const* what) {
            if (!refresh_traced)
                return;
            refresh_clock::time_point const now = refresh_clock::now();
            char part[64];
            std::snprintf(part, sizeof part, " %s %.2f", what, std::chrono::duration<double, std::milli>(now - mark).count());
            refresh_line += part;
            mark = now;
        };
        std::string const signature = sheet_signature(*tab.document) + css::scripted_sheets_signature(*tab.document);
        lap("signature");
        if (signature != tab.sheet_signature && tab.style_set) {
            // SASHFOLD_TRACE_FRAMES: where the page's sheets changed.
            static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); return asked && *asked && *asked != '0'; }();
            if (traced) {
                std::size_t at = 0;
                while (at < signature.size() && at < tab.sheet_signature.size() && signature[at] == tab.sheet_signature[at])
                    ++at;
                std::cerr << "sheets: " + trace_stamp() + "changed at " + std::to_string(at) + " of " + std::to_string(signature.size())
                        + ": was \"" + tab.sheet_signature.substr(at, 60) + "\" now \"" + signature.substr(at, 60) + "\"\n";
            }
        }
        if (signature != tab.sheet_signature || !tab.style_set) {
            Stopwatch const collecting(profile.sheets_ms);
            ++profile.sheet_collections;
            // The head's <meta> policies, for a page parsed without scripts.
            if (policy)
                bindings::adopt_meta_policies(*policy, *tab.document);
            css::InlineSheetCheck inline_check;
            if (policy) {
                inline_check = [policy](dom::Element const& style, std::string_view text) {
                    dom::Attr const* const nonce = style.find_attribute("nonce");
                    return !policy->inline_refusal(net::InlineKind::Style, nonce ? nonce->value : std::string(), text);
                };
            }
            std::vector<css::LinkSheetOutcome> links;
            tab.sheets = css::collect_stylesheets(*tab.document, &page_url, fetch_sheet, media_context(), inline_check, &links);
            // Each stylesheet link's load or error event, once for each sheet
            // it names (HTML §4.6.7): the page may be waiting on it.
            std::unordered_map<dom::Element const*, std::string> heard;
            for (css::LinkSheetOutcome& link : links) {
                auto const before = tab.link_sheets.find(link.element);
                if ((before == tab.link_sheets.end() || before->second != link.url) && tab.realm)
                    tab.realm->resource_settled(*link.element, link.loaded);
                heard.emplace(link.element, std::move(link.url));
            }
            tab.link_sheets = std::move(heard);
            // The lists' element-hiding rules for this page, last, so their
            // !important beats the page's own.
            if (net::Blocklists const* const lists = loader.content_lists()) {
                if (std::optional<css::SheetSource> hiding = cosmetic_sheet(*lists, page_url, *tab.document))
                    tab.sheets.push_back(std::move(*hiding));
            }
            Stopwatch const fonting(profile.fonts_ms);
            if (text::page_fonts_on_demand()) {
                // Nothing is asked for here: a font is fetched when the
                // page's text first needs it (load_font), which is the only
                // way to know that it does. The ones asked for already are
                // taken as they have come, and the moment a font is given
                // to come from the cache starts over.
                tab.font_grace_ms = 50;
                bool owed = false;
                tab.fonts = collect_fonts(
                    tab,
                    [&](net::Url const& url, std::string_view nonce) { return fetch_font_bytes(tab, page_url, url, nonce); },
                    owed);
                tab.fonts_owed = owed;
            } else {
                collect_every_font(tab, page_url, fetch_font);
            }
            tab.fonts_taken_at = std::chrono::steady_clock::now();
            tab.style_set.reset();
            tab.sheet_signature = signature;
        }
        lap("sheets");
        std::optional<css::RestyleOutcome> const restyled = restyle(tab);
        lap(restyled && !restyled->whole && !restyled->layout ? "restyle-nolayout" : "restyle");
        auto const fetch_image = [&](net::Url const& url) -> std::optional<std::vector<std::uint8_t>> {
            net::RequestGuard const guard = policy ? policy->guard(net::ResourceKind::Image) : net::RequestGuard {};
            net::FetchResult result = loader.load_subresource(url, page_url, referrer_for(&page_url, url),
                net::ResourceKind::Image, guard, tab.container);
            if (!result.response || result.response->status != 200)
                return std::nullopt;
            note_picture_origin(*tab.picture_origins, url, *result.response);
            return std::move(result.response->body);
        };
        // Pictures are decoded once: only a page with an <img> not seen yet
        // is walked again (the fetches come from the cache; the decoding
        // does not).
        // An object or an embed its realm decided shows a picture is walked
        // for too, once.
        layout::EmbeddedStates const embedded = tab.realm ? bindings::embedded_states(*tab.realm) : layout::EmbeddedStates {};
        bool const unfetched_embedded = std::any_of(embedded.begin(), embedded.end(), [&tab](auto const& decided) {
            return decided.second == layout::Embedded::Image && !tab.images.contains(decided.first);
        });
        {
            Stopwatch const collecting(profile.images_ms);
            forget_changed_pictures(tab);
            if (tab.images.empty() || has_unfetched_image(*tab.document, tab.images) || unfetched_embedded) {
                // Every picture the page will want is asked for first, all
                // at once — the same walk with nothing fetched, so the
                // sources are the ones the passes below will choose — and
                // the passes then find them arriving together.
                {
                    std::vector<net::Url> wanted;
                    ImageFetcher const note = [&wanted](net::Url const& url) -> std::optional<std::vector<std::uint8_t>> {
                        wanted.push_back(url);
                        return std::nullopt;
                    };
                    collect_images(*tab.document, &page_url, note, media_context(), tab.realm ? &embedded : nullptr,
                        ImagePass { &tab.images, 0, nullptr, {} });
                    collect_background_images(tab.styles, note, &tab.backgrounds);
                    for (net::Url const& url : wanted) {
                        if (std::shared_ptr<net::FetchTicket> ticket
                            = ask_ahead(tab, page_url, url, net::ResourceKind::Image, tab.policy.get());
                            ticket && !ticket->done())
                            tab.pictures_coming.push_back(std::move(ticket));
                    }
                    tab.pictures_asked_ahead = tab.pictures_asked_ahead || !tab.pictures_coming.empty();
                    tab.pictures_taken_at = std::chrono::steady_clock::now();
                }
                // One pass now, of what is here, so the page shows; what is
                // on its way is taken as it comes, a pass per batch.
                bool more = false;
                layout::ImageMap fresh = collect_images(*tab.document, &page_url, fetch_image, media_context(),
                    tab.realm ? &embedded : nullptr, ImagePass { &tab.images, images_per_pass, &more, picture_arrived(tab), tab.pictures_ahead.get() });
                take_pictures(tab, fresh);
                tab.images_owed = more;
            }
            // The backgrounds the styles name now that were not had before.
            for (auto& [url, bitmap] : collect_background_images(tab.styles, fetch_image, &tab.backgrounds, tab.pictures_ahead.get()))
                tab.backgrounds[url] = std::move(bitmap);
        }
        lap("pictures");
        if (!entry->unloaded) // a restored entry keeps its saved title until its page arrives
            entry->title = find_title(*tab.document);
        // The page's icon: the last <link rel=icon>, else /favicon.ico on a
        // web scheme; fetched once per URL through the same loader, decoded
        // by what its bytes say, an ICO at the tab's size. A page with none,
        // or one whose icon fails, draws no icon and its title stays put.
        std::optional<net::Url> icon_url;
        if (std::string const href = find_icon_href(*tab.document); !href.empty()) {
            net::Url const base = base_of(tab, *entry);
            icon_url = net::parse_url(href, &base);
        } else if (is_web_scheme(page_url.scheme) && !entry->internal) {
            icon_url = net::parse_url("/favicon.ico", &page_url); // not for an error page: no request to a site that failed or was refused
        }
        std::string const icon_key = icon_url ? icon_url->serialize() : std::string();
        if (icon_key != tab.favicon_key) {
            tab.favicon_key = icon_key;
            tab.favicon.reset();
            if (icon_url) {
                if (std::optional<std::vector<std::uint8_t>> const bytes = fetch_image(*icon_url);
                    bytes && bytes->size() <= max_icon_bytes) {
                    if (std::optional<Bitmap> decoded = decode_image_bytes(*bytes, theme.tab_icon_size))
                        tab.favicon = std::make_shared<Bitmap const>(std::move(*decoded));
                }
            }
        }
        // A bookmarked page's icon is kept with its bookmark: the bar shows it
        // when the page is not open.
        if (tab.favicon) {
            if (BookmarkNode const* const marked = bookmarks.find_url(entry->final_url.serialize()); marked && marked->icon.empty()) {
                std::vector<std::uint8_t> const png = encode_png(*tab.favicon);
                bookmarks.set_icon(marked->id, std::string(png.begin(), png.end()));
            }
        }
        lap("title+icon");
        relayout(tab);
        lap("relayout");
        if (refresh_traced)
            std::cerr << "refresh:" + refresh_line + "\n";
        tab.page_mutations = tab.realm ? tab.realm->tree_mutation_count() : 0;
        tab.page_style_mutations = tab.realm ? tab.realm->style_mutation_count() : 0;
    }

    // (An entry a session restored keeps the title it was saved with until
    // its page arrives; the line above that reads the title is guarded.)

    void render(Tab& tab)
    {
        if (pages_in_engines) {
            // The page is its engine's to draw. An engine just made has
            // drawn the blank page its tab began as; any other is asked to
            // draw the entry its tab stands on.
            bool const made_now = !tab.engine;
            Engine& engine = *engine_of(tab);
            if (!(made_now && engine.began_blank))
                ask(tab, [](Browser& shell) { shell.m_impl->render(shell.m_impl->tabs.front()); });
            dirty.mark();
            return;
        }
        HistoryEntry* const entry = tab.current();
        // The accessibility tree and the realm go before the document they
        // point into.
        tab.accessibility.reset();
        tab.realm.reset();
        tab.console.clear();
        if (!entry) {
            tab.document.reset();
            tab.controls = {};
            tab.scrolls.clear();
            tab.applied.clear();
            tab.scroller = nullptr;
            tab.inspected = nullptr;
            forget_page(tab);
            tab.frames.clear();
            return;
        }
        // The new-tab page is of the moment it is shown, not of its first
        // opening: coming back to it gets the time now and the next picture.
        if (is_about_newtab(entry->url))
            set_document(*entry, new_tab_document());
        std::string const& type = entry->content_type;
        std::string generated;
        std::string_view source = bytes_view(entry->bytes);
        DocumentKind const shown_as = document_kind(type);
        bool const html = shown_as == DocumentKind::Page;
        if (!html) {
            std::string const shown_url = entry->final_url.serialize();
            if (shown_as == DocumentKind::Text)
                generated = text_page(shown_url, entry->bytes);
            else if (shown_as == DocumentKind::Image)
                generated = image_document_page(shown_url, download_file_name(nullptr, entry->final_url));
            else if (shown_as == DocumentKind::Media)
                generated = media_document_page(shown_url, download_file_name(nullptr, entry->final_url));
            else
                generated = unsupported_content_page(shown_url, type, entry->bytes.size());
            source = generated;
        }
        tab.document = std::make_unique<dom::Document>();
        tab.layout_cache->clear(); // keyed by element, as the scroll offsets below
        tab.laid_pictures.clear();
        tab.controls = {}; // a new document: nothing typed into it yet
        // ⛔ And nothing scrolled in it. These are keyed by element, and the
        // elements of the document being replaced are about to be freed: a
        // new document that happens to put an element at the same address
        // would inherit a scroll offset belonging to a page that is gone.
        tab.scrolls.clear();
        tab.applied.clear();
        tab.scroller = nullptr;
        tab.inspected = nullptr;
        forget_page(tab);
        tab.tree_scroll = 0;
        tab.images.clear();
        tab.image_sources.clear();
        tab.link_sheets.clear();
        tab.picture_origins->clear();
        tab.pictures_coming.clear(); // the pictures of the page that is going
        tab.pictures_asked_ahead = false;
        tab.backgrounds.clear();
        tab.frames.clear();
        tab.sheets.clear();
        tab.sheet_texts.clear();
        tab.sheet_failures.clear();
        tab.fonts.clear();
        // The fonts of the page that is going are asked for no more: its
        // loader is emptied for whatever still holds one of its waits.
        tab.fonts_asked.clear();
        tab.font_bytes.clear();
        tab.fonts_coming.clear();
        tab.fonts_owed = false;
        if (tab.font_loader)
            *tab.font_loader = nullptr;
        tab.font_loader.reset();
        tab.style_set.reset();
        tab.sheet_signature.clear();
        tab.styles.clear();
        tab.style_record = {};
        tab.paint_stamps.clear();
        ++tab.paint_epoch;
        tab.layout = layout::LayoutResult {};
        tab.runs.clear();
        tab.selection.reset();
        tab.page_mutations = ~std::uint64_t(0); // nothing computed yet: the first question computes
        tab.layout_cache->clear(); // boxes of another document
        tab.scroll_y = entry->scroll_y;
        // The page's policy, from its headers now and from its <meta>
        // elements as the parse meets them; every violation is a console
        // line of the page's.
        tab.policy = std::make_shared<net::ContentSecurityPolicy>(entry->final_url);
        tab.policy->set_reporter([this, document = tab.document.get()](std::string_view message) {
            if (Tab* const owner = tab_of(document)) {
                if (owner->console.size() >= 500)
                    owner->console.erase(owner->console.begin());
                owner->console.push_back("error: " + std::string(message));
            }
        });
        for (std::string const& header : entry->csp_headers)
            tab.policy->add_header(header, false);
        for (std::string const& header : entry->csp_report_only_headers)
            tab.policy->add_header(header, true);
        tab.policy->set_cross_origin_policies(entry->cross_origin_headers);
        // The page is parsed with its scripts running, each as its end tag
        // goes by; a script that asks for a box gets the page laid out as
        // it stands. A document sandboxed without allow-scripts parses with
        // scripting off, so its <noscript> content shows.
        // What its markup names is asked for before the parse begins, which
        // waits for each script where it stands.
        if (html)
            ask_ahead_for_markup(tab, entry->final_url, source, tab.policy.get());
        tab.realm = make_realm(tab, entry->final_url);
        script_started = std::chrono::steady_clock::now();
        html::parse_document_bytes_into(*tab.document, source,
            tab.policy->sandbox_allows_scripts() ? tab.realm.get() : nullptr);
        tab.realm->document_parsed();
        refresh_page(tab);
        if (entry->scroll_y == 0 && entry->final_url.fragment && !entry->final_url.fragment->empty())
            scroll_to_fragment(tab, *entry->final_url.fragment);
        dirty.mark();
    }

    // The element a window point lands on: what is uppermost there.
    dom::Element const* element_under(Tab const& tab, int x, int y) const
    {
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        if (!point)
            return nullptr;
        return target_at(tab.layout.root, point->first, point->second, tab.styles);
    }

    // A window key as a page sees it.
    static bindings::KeyInit key_init_for(KeyEvent const& key)
    {
        bindings::KeyInit init;
        init.ctrl = key.ctrl;
        init.shift = key.shift;
        init.alt = key.alt;
        auto const named = [&](char const* name, int code) {
            init.key = name;
            init.code = name;
            init.key_code = code;
        };
        switch (key.key) {
        case Key::Enter: named("Enter", 13); break;
        case Key::Escape: named("Escape", 27); break;
        case Key::Backspace: named("Backspace", 8); break;
        case Key::Delete: named("Delete", 46); break;
        case Key::Tab: named("Tab", 9); break;
        case Key::Space:
            init.key = " ";
            init.code = "Space";
            init.key_code = 32;
            break;
        case Key::Left: named("ArrowLeft", 37); break;
        case Key::Right: named("ArrowRight", 39); break;
        case Key::Up: named("ArrowUp", 38); break;
        case Key::Down: named("ArrowDown", 40); break;
        case Key::Home: named("Home", 36); break;
        case Key::End: named("End", 35); break;
        case Key::PageUp: named("PageUp", 33); break;
        case Key::PageDown: named("PageDown", 34); break;
        case Key::F5: named("F5", 116); break;
        case Key::F10: named("F10", 121); break;
        case Key::F12: named("F12", 123); break;
        case Key::Menu: named("ContextMenu", 93); break;
        case Key::Letter: {
            char32_t const upper = key.letter;
            if (upper >= U'0' && upper <= U'9') {
                init.key = std::string(1, static_cast<char>(upper));
                init.code = "Digit" + init.key;
            } else if (upper < U'A' || upper > U'Z') {
                // A punctuation key: its code by where it sits on a US
                // keyboard (UI Events KeyboardEvent code), its key the
                // character it gives — Shift's on that keyboard — and the
                // keyCode every browser gives it.
                struct Punctuation {
                    char32_t plain;
                    char shifted;
                    char const* code;
                    int key_code;
                };
                static constexpr Punctuation table[] = {
                    { U'-', '_', "Minus", 189 }, { U'=', '+', "Equal", 187 }, { U'[', '{', "BracketLeft", 219 },
                    { U']', '}', "BracketRight", 221 }, { U'\\', '|', "Backslash", 220 }, { U';', ':', "Semicolon", 186 },
                    { U'\'', '"', "Quote", 222 }, { U',', '<', "Comma", 188 }, { U'.', '>', "Period", 190 },
                    { U'/', '?', "Slash", 191 }, { U'`', '~', "Backquote", 192 },
                };
                init.key = std::string(1, static_cast<char>(upper));
                init.key_code = static_cast<int>(upper);
                for (Punctuation const& row : table) {
                    if (row.plain == upper) {
                        if (key.shift)
                            init.key = std::string(1, row.shifted);
                        init.code = row.code;
                        init.key_code = row.key_code;
                    }
                }
                // What the layout really gave, where the window says.
                if (key.produced >= 0x20 && key.produced != 0x7F) {
                    init.key.clear();
                    append_utf8(init.key, key.produced);
                }
                break;
            } else {
                init.key = std::string(1, static_cast<char>(key.shift ? upper : upper - U'A' + U'a'));
                init.code = "Key" + std::string(1, static_cast<char>(upper));
            }
            init.key_code = static_cast<int>(upper);
            break;
        }
        case Key::None: break;
        }
        return init;
    }

    static std::optional<float> fragment_top(layout::Fragment const& fragment,
        dom::Element const* target)
    {
        if (fragment.element == target)
            return fragment.y;
        for (layout::TextRun const& run : fragment.runs) {
            for (dom::Node const* node = run.element; node; node = node->parent()) {
                if (node == target)
                    return run.baseline_y - run_metrics(run).ascent;
            }
        }
        for (layout::Fragment const& child : fragment.children) {
            if (std::optional<float> const top = fragment_top(child, target))
                return top;
        }
        return std::nullopt;
    }

    void scroll_to_fragment(Tab& tab, std::string const& fragment)
    {
        if (!tab.document)
            return;
        dom::Element const* const target = find_anchor_target(*tab.document, fragment);
        // :target is the element the fragment names, or none (selectors-4 §10.2).
        tab.document->set_target(target);
        if (!target)
            return;
        // Tab goes on from the target (HTML §7.4.6.3 "scroll to the
        // fragment": the sequential focus navigation starting point).
        tab.focus_start = target;
        // A target inside a box that scrolls needs that box moved as well;
        // its box is read again after each one, having travelled with it. A
        // target with no box of its own — an anchor that is only a name —
        // still moves the page below.
        if (layout::Fragment const* const box = fragment_for(tab.layout.root, target)) {
            auto const box_of_target = [box] {
                return Rect { static_cast<int>(box->x), static_cast<int>(box->y),
                    static_cast<int>(box->width) + 1, static_cast<int>(box->height) + 1 };
            };
            std::vector<layout::Fragment const*> chain;
            if (scroll_chain(tab.layout.root, box, nullptr, chain) && !chain.empty())
                reveal_within_boxes(tab, chain, box_of_target);
        }
        if (std::optional<float> const top = fragment_top(tab.layout.root, target))
            set_scroll(tab, static_cast<int>(*top));
    }

    // --- Loading -----------------------------------------------------------------

    void queue(std::size_t tab_index, net::Url url, Mode mode, bool https_first = false,
        std::optional<PostedForm> post = std::nullopt)
    {
        if (tab_index >= tabs.size())
            return;
        if (pages_in_engines) {
            // The load is the page's engine's to make, from the tab as it
            // stands there.
            ask(tabs[tab_index], [url, mode, https_first, post](Browser& shell) {
                shell.m_impl->queue(0, url, mode, https_first, post);
            });
            dirty.mark();
            return;
        }
        tabs[tab_index].status = "Loading " + url.serialize();
        // What an internal page's address asks to be done — a bookmark
        // removed, a theme put on — is honoured only when it was asked from
        // that page: one of its links or forms, or the reader's typing over
        // it. A page of the web can name such an address too, in a link or a
        // script. Decided now, as it is asked, not as it is performed: a page
        // can ask for two loads in a row, the internal page and then the
        // act, and by the second the tab is showing the first.
        HistoryEntry const* const from = tabs[tab_index].current();
        bool const own_page = from && from->internal && from->url.scheme == "about" && url.scheme == "about"
            && from->url.serialize_path() == url.serialize_path();
        pending.push_back(Pending { tab_index, std::move(url), mode, https_first, own_page, std::move(post) });
        dirty.mark();
    }

    static void set_document(HistoryEntry& entry, std::string const& html)
    {
        entry.bytes.assign(html.begin(), html.end());
        entry.content_type = "text/html";
    }

    void fail_entry(HistoryEntry& entry, net::Url const& url, std::string const& error)
    {
        entry.internal = true;
        entry.error = error;
        std::string const host = host_of(url);
        if (error.find("certificate validation failed") != std::string::npos) {
            // "certificate validation failed: <reason> [sha256 <hex>]", the
            // fingerprint where the validator is ours (TlsPosix).
            std::size_t const after = error.rfind("certificate validation failed");
            std::string reason = error.substr(after + 29);
            if (reason.starts_with(": "))
                reason.erase(0, 2);
            std::string fingerprint;
            if (std::size_t const mark = reason.find(" [sha256 "); mark != std::string::npos) {
                std::size_t const end = reason.find(']', mark);
                fingerprint = reason.substr(mark + 9, end == std::string::npos ? std::string::npos : end - mark - 9);
                reason.erase(mark);
            }
            // The way on, unless the site asked to be reached securely only
            // (HSTS: neither Chrome nor Firefox lets it be passed) or the
            // certificate is revoked.
            std::string proceed;
            std::string no_proceed;
            if (reason.find("revoked") != std::string::npos) {
                no_proceed = "A revoked certificate cannot be passed.";
            } else if (loader.requires_https(host)) {
                no_proceed = host + " normally uses encryption to protect your information and has asked browsers to "
                                    "connect to it securely only, so you cannot go on to it now.";
            } else if (!fingerprint.empty()) {
                std::array<std::uint8_t, 16> secret {};
                platform::fill_random(secret);
                std::string token;
                for (std::uint8_t const byte : secret) {
                    token += "0123456789abcdef"[byte >> 4];
                    token += "0123456789abcdef"[byte & 15];
                }
                entry.certificate_token = token;
                entry.certificate_host = host;
                entry.certificate_sha256 = fingerprint;
                proceed = "about:certificate?proceed=" + token;
            }
            set_document(entry, certificate_error_page(host, url.serialize(), reason, proceed, no_proceed));
            entry.error = "Certificate validation failed for " + host;
        } else if (error.starts_with("kept off by ") || error.starts_with("blocked by ")) {
            // The loader's blocklists refused the navigation: "<why> <list>: <rule>".
            bool const nefarious = error.starts_with("kept off by ");
            std::string const rest = error.substr(nefarious ? 12 : 11);
            std::size_t const colon = rest.find(": ");
            std::string const list = colon == std::string::npos ? rest : rest.substr(0, colon);
            std::string const rule = colon == std::string::npos ? std::string() : rest.substr(colon + 2);
            set_document(entry, blocked_page(url.serialize(), list, rule, nefarious));
            entry.error = (nefarious ? "Kept off " : "Blocked ") + host + " (" + list + ")";
        } else {
            set_document(entry, error_page("Sashfold can't reach " + host, error, url.serialize()));
        }
    }

    // A response the engine cannot render, or one the server marked as an
    // attachment: saved with the mark of the web, never opened, and the
    // page says what landed where. Returns the status-bar text.
    std::string receive_download(HistoryEntry& entry, net::FetchResponse& response,
        std::string const* disposition, std::string const& referrer)
    {
        std::string const name = download_file_name(disposition, response.final_url);
        std::string const type = entry.content_type;
        std::string const url = response.final_url.serialize();
        // A theme of Firefox's or Chrome's: converted into the reader's themes
        // from the bytes that arrived, offered from now on, and put on. No
        // file is saved for it and the reader's page stays (see perform).
        if (std::optional<std::string> const put_on = adopt_theme(name, type, response.body)) {
            theme_adopted = true;
            return "Theme put on: " + *put_on + " \xe2\x80\x94 it is under Themes in the menu from now on";
        }
        entry.internal = true;
        if (downloads_directory.empty()) {
            set_document(entry, unsupported_content_page(url, type, response.body.size()));
            return "Not saved, no downloads folder: " + name + " ("
                + std::to_string(response.body.size()) + " bytes)";
        }
        DownloadResult const saved
            = save_download(downloads_directory, name, response.body, response.final_url, referrer);
        if (!saved.error.empty()) {
            set_document(entry, error_page("Download failed", saved.error, url));
            return "Download failed: " + saved.error;
        }
        set_document(entry,
            download_page(saved.file_name, saved.path, response.body.size(), type, saved.marked));
        return "Downloaded " + saved.file_name + " (" + std::to_string(response.body.size())
            + " bytes)";
    }

    // What arrived is a browser theme — by its name (.xpi, .crx, .zip) or by
    // the type it came as — and converts as one: written among the reader's
    // themes, offered from now on, and put on. Its name; nothing for what is
    // anything else (an extension that is no theme, a zip of something else),
    // which is then the download it would have been.
    std::optional<std::string> adopt_theme(std::string const& name, std::string const& type,
        std::vector<std::uint8_t> const& bytes)
    {
        if (user_themes_directory.empty())
            return std::nullopt;
        bool const firefox = ascii_ci_equals(type, "application/x-xpinstall") || name.ends_with(".xpi");
        bool const chrome = ascii_ci_equals(type, "application/x-chrome-extension") || name.ends_with(".crx");
        if (!firefox && !chrome && !name.ends_with(".zip"))
            return std::nullopt;
        std::vector<std::string> problems;
        std::optional<ImportedTheme> const imported = import_browser_theme_archive(bytes,
            firefox  ? std::optional<BrowserThemeKind>(BrowserThemeKind::Firefox)
            : chrome ? std::optional<BrowserThemeKind>(BrowserThemeKind::Chrome)
                     : std::nullopt,
            name, &problems);
        if (!imported)
            return std::nullopt;
        std::optional<std::string> const written = write_imported_theme(*imported,
            (std::filesystem::path(user_themes_directory) / "converted").string(), &problems);
        std::optional<Theme> const converted = written ? Theme::load(*written, &problems) : std::nullopt;
        if (!converted)
            return std::nullopt;
        bool const offered = std::any_of(theme_presets.begin(), theme_presets.end(),
            [&](Browser::ThemePreset const& preset) { return preset.path == *written; });
        if (!offered) {
            theme_presets.push_back({ converted->name, *written });
            if (engine_self) {
                ask_shell([preset = theme_presets.back()](Impl& shell, std::size_t) {
                    shell.theme_presets.push_back(preset);
                    shell.tell_pages([presets = shell.theme_presets](Browser& page) { page.set_theme_presets(presets); });
                });
            }
        }
        put_on_theme(*written);
        return converted->name;
    }

    // about:themes (ui/ThemeGallery.h): the reader's themes to put on, the
    // gallery of Firefox's — read from the add-ons site's catalogue now,
    // because the page was opened, and at no other time — and the box for a
    // Chrome theme's address. What the address asks for (?use, ?crx) is done
    // on the way.
    std::string themes_document(net::Url const& url, std::size_t tab_index, bool reload, bool own_page)
    {
        ThemesPage page;
        page.query = gallery_query_of(url.query);
        // Asked from anywhere but this page, the address is only looked at.
        if (!own_page) {
            page.query.use.reset();
            page.query.crx.reset();
        }
        page.can_adopt = !user_themes_directory.empty();
        page.notice = std::move(themes_notice);
        themes_notice.clear();
        if (page.query.use && *page.query.use < theme_presets.size()) {
            Browser::ThemePreset const chosen = theme_presets[*page.query.use];
            put_on_theme(chosen.path);
            page.notice = "Put on: " + chosen.name;
        }
        if (page.query.crx) {
            std::optional<std::string> const id = chrome_theme_id(*page.query.crx);
            std::optional<net::Url> const crx = id ? net::parse_url(chrome_crx_url(*id)) : std::nullopt;
            if (crx) {
                // Fetched like any address; what arrives is a theme, and is put on.
                queue(tab_index, *crx, Mode::Push);
                page.notice = "Fetching that theme from the Chrome Web Store\xe2\x80\xa6";
            } else {
                page.notice = "That is no Chrome Web Store address or id: an id is thirty-two letters, a to p.";
            }
        }
        for (Browser::ThemePreset const& preset : theme_presets)
            page.own.push_back({ preset.name, preset.name == base_theme.name });

        // A harness names a file to read in the catalogue's place; the
        // catalogue itself is asked by a search address.
        bool const catalogue = theme_gallery_api.starts_with("https://") || theme_gallery_api.starts_with("http://");
        std::string const asked = catalogue ? amo_search_url(theme_gallery_api, page.query) : theme_gallery_api;
        if (std::optional<net::Url> const source = net::parse_url(asked)) {
            std::string const container = tab_index < tabs.size() ? tabs[tab_index].container : std::string();
            net::FetchResult result = loader.load(*source, "", reload, container);
            if (!result.response) {
                page.gallery_error = result.error;
            } else if (result.response->status != 200 && result.response->status != 0) {
                page.gallery_error = "the catalogue answered " + std::to_string(result.response->status);
            } else {
                page.gallery = parse_amo_search(bytes_view(result.response->body), result.response->final_url.serialize());
                if (!page.gallery)
                    page.gallery_error = "what came back is not the catalogue's answer";
            }
        } else {
            page.gallery_error = "no catalogue address";
        }
        return themes_page(page);
    }

    // The themes page in a tab of its own, in front — or the tab that has it.
    void open_themes_page()
    {
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            HistoryEntry const* const entry = tabs[i].current();
            if (entry && entry->url.scheme == "about" && entry->url.serialize_path() == "themes") {
                select_tab(i);
                return;
            }
        }
        if (std::optional<net::Url> const themes = net::parse_url("about:themes"))
            open_tab_in({}, *themes);
    }

    void show_internal(std::string const& html, net::Url const& url, std::string const& status)
    {
        Tab* const tab = active_tab();
        if (!tab)
            return;
        if (pages_in_engines) {
            ask(*tab, [html, url, status](Browser& shell) { shell.m_impl->show_internal(html, url, status); });
            return;
        }
        HistoryEntry entry;
        entry.url = url;
        entry.final_url = url;
        entry.internal = true;
        entry.error = status;
        set_document(entry, html);
        commit(*tab, std::move(entry), Mode::Push);
        tab->status = status;
        sync_address();
    }

    void commit(Tab& tab, HistoryEntry entry, Mode mode)
    {
        if (mode == Mode::Push || tab.history.empty()) {
            if (!tab.history.empty())
                tab.history.resize(tab.index + 1);
            tab.history.push_back(std::move(entry));
            tab.index = tab.history.size() - 1;
        } else {
            entry.scroll_y = tab.history[tab.index].scroll_y;
            tab.history[tab.index] = std::move(entry);
        }
        render(tab);
    }

    bool perform(Pending const& load)
    {
        if (load.tab >= tabs.size())
            return false;
        Tab& tab = tabs[load.tab];
        if (load.url.scheme == k_pdf_scheme) {
            // The viewer's download button: its document saved as it came,
            // the viewer left where it is. Only that document's own viewer
            // may ask.
            HistoryEntry const* const from = tab.current();
            std::shared_ptr<PdfHandle> const handle = find_pdf(load.url.host);
            if (handle && from && from->pdf == handle && load.url.serialize_path() == "/file") {
                if (downloads_directory.empty()) {
                    tab.status = "Not saved, no downloads folder: " + handle->file_name;
                } else {
                    // With what the reader typed into its form fields, as Chrome's viewer saves it.
                    std::vector<std::uint8_t> const bytes = pdf_bytes_to_save(*handle);
                    DownloadResult const saved = save_download(downloads_directory, handle->file_name, bytes, handle->url, "");
                    tab.status = saved.error.empty() ? "Downloaded " + saved.file_name + " (" + std::to_string(bytes.size()) + " bytes)"
                                                     : "Download failed: " + saved.error;
                }
            }
            dirty.mark();
            return true;
        }
        // The certificate warning's "Proceed": honored only while the tab
        // shows that warning, by the random token its own link carries — a
        // page that names the address cannot know it. The exception is made
        // for that host and that certificate, and the site is loaded again in
        // the warning's place; any other use of the address is let go.
        if (load.url.scheme == "about" && load.url.serialize_path() == "certificate") {
            HistoryEntry const* const shown = tab.current();
            std::string const asked = load.url.query && load.url.query->starts_with("proceed=") ? load.url.query->substr(8) : std::string();
            if (shown && shown->internal && !shown->certificate_token.empty() && asked == shown->certificate_token) {
                platform::add_certificate_exception(shown->certificate_host, shown->certificate_sha256);
                net::Url const site = shown->url;
                queue(load.tab, site, Mode::Replace);
            }
            dirty.mark();
            return true;
        }
        // A load on its way for this tab is let go of: this one takes its place.
        tab.navigating.reset();
        HistoryEntry const* const from = tab.current();
        HistoryEntry entry;
        entry.url = load.url;
        entry.final_url = load.url;
        bool fell_back_to_http = false;
        std::string download_status;
        entry.navigation_started = script_now();

        if (load.url.scheme == "about" && load.url.serialize_path() == "sashfold") {
            set_document(entry, about_sashfold_page(newer_version, update_checks, update_waits, update_installs));
            entry.internal = true;
            entry.status = 200;
        } else if (is_about_newtab(load.url)) {
            set_document(entry, new_tab_document());
            entry.internal = true;
            entry.status = 200;
        } else if (load.url.scheme == "about" && load.url.serialize_path() == "bookmarks") {
            set_document(entry, bookmarks_document(load.url, entry, load.tab, load.own_page));
            entry.internal = true;
            entry.status = 200;
        } else if (load.url.scheme == "about" && load.url.serialize_path() == "themes") {
            set_document(entry, themes_document(load.url, load.tab, load.mode == Mode::Reload, load.own_page));
            entry.internal = true;
            entry.status = 200;
        } else if (load.url.scheme == "view-source") {
            std::optional<net::Url> const inner = net::parse_url(load.url.serialize_path());
            if (!inner) {
                fail_entry(entry, load.url, "view-source: needs a URL after it");
            } else {
                net::FetchResult result = loader.load(*inner, "", load.mode == Mode::Reload, tab.container);
                if (!result.response) {
                    fail_entry(entry, *inner, result.error);
                } else {
                    set_document(entry, source_page(inner->serialize(), result.response->body));
                    entry.internal = true;
                    entry.status = result.response->status;
                    entry.from_cache = result.response->from_cache;
                }
            }
        } else if (load.url.scheme == "reader") {
            // The page behind the reader: fetched like any document, then
            // reduced to its article.
            std::optional<net::Url> const inner = net::parse_url(load.url.serialize_path());
            if (!inner) {
                fail_entry(entry, load.url, "reader: needs a URL after it");
            } else {
                net::FetchResult result = loader.load(*inner, "", load.mode == Mode::Reload, tab.container);
                if (!result.response) {
                    fail_entry(entry, *inner, result.error);
                } else {
                    std::unique_ptr<dom::Document> const document
                        = html::parse_document_bytes(bytes_view(result.response->body));
                    set_document(entry, reader_page(*document, html::document_base_url(*document, result.response->final_url)));
                    entry.internal = true;
                    entry.status = result.response->status;
                    entry.from_cache = result.response->from_cache;
                }
            }
        } else {
            std::string const referrer = referrer_for(from ? &from->final_url : nullptr, load.url);
            // A page of the web is fetched on another thread, where the
            // loader can: the load is begun here and taken up again when its
            // document has come (advance_navigations), and the window is the
            // reader's in between — the page it shows, the other tabs, the
            // strip and the bar. Whatever the tab was waiting for before
            // this is let go of.
            if (load.url.scheme == "http" || load.url.scheme == "https") {
                std::shared_ptr<net::BodyTap> tap = load.post ? nullptr : std::make_shared<net::BodyTap>();
                if (std::shared_ptr<net::FetchTicket> ticket = load.post
                        ? loader.submit_ahead(load.url, referrer, *load.post, tab.container)
                        : loader.load_ahead(load.url, referrer, load.mode == Mode::Reload, tab.container, tap)) {
                    Navigating navigating;
                    navigating.load = load;
                    navigating.referrer = referrer;
                    navigating.document = std::move(ticket);
                    navigating.tap = std::move(tap);
                    navigating.started = entry.navigation_started;
                    tab.navigating = std::move(navigating);
                    // A new document: its scripts are parsed for its own page.
                    tab.scripts_ahead.reset();
                    // And its pictures decoded for it: the last page's are let go.
                    tab.pictures_ahead = std::make_shared<PictureDecodes>();
                    dirty.mark();
                    return true;
                }
            }
            net::FetchResult result = load.post ? loader.submit(load.url, referrer, *load.post, tab.container)
                                                : loader.load(load.url, referrer, load.mode == Mode::Reload, tab.container);
            if (!result.response && load.https_first && !load.post
                && result.error.find("could not connect") != std::string::npos) {
                // HTTPS-first: a host that does not answer on 443 gets one
                // plain-HTTP try, and the address bar says so.
                net::Url http = load.url;
                http.scheme = "http";
                net::FetchResult retry = loader.load(http, referrer, load.mode == Mode::Reload, tab.container);
                if (retry.response) {
                    result = std::move(retry);
                    entry.url = http;
                    fell_back_to_http = true;
                }
            }
            if (!take_response(tab, load, entry, result, referrer, download_status))
                return true;
        }
        commit_loaded(tab, load, std::move(entry), download_status, fell_back_to_http);
        return true;
    }

    // What a fetched document's response makes of the entry being loaded:
    // where it ended up, its status and type, the policies its headers
    // state, and its bytes — or, for what is no page, the download it
    // becomes. False when the load ends here with nothing to show in the
    // tab: what arrived was a theme, and it is on.
    bool take_response(Tab& tab, Pending const& load, HistoryEntry& entry, net::FetchResult& result,
        std::string const& referrer, std::string& download_status)
    {
        if (!result.response) {
            fail_entry(entry, entry.url, result.error);
            return true;
        }
        net::FetchResponse& response = *result.response;
        entry.final_url = response.final_url;
        entry.status = response.status;
        entry.from_cache = response.from_cache;
        if (std::string const* const type = net::find_header(response.headers, "content-type"))
            entry.content_type = *type;
        for (net::Header const& header : response.headers) {
            if (ascii_ci_equals(header.name, "content-security-policy"))
                entry.csp_headers.push_back(header.value);
            else if (ascii_ci_equals(header.name, "content-security-policy-report-only"))
                entry.csp_report_only_headers.push_back(header.value);
            else if (ascii_ci_equals(header.name, "cross-origin-embedder-policy") || ascii_ci_equals(header.name, "cross-origin-opener-policy"))
                entry.cross_origin_headers.push_back(header);
        }
        std::string const* const disposition = net::find_header(response.headers, "content-disposition");
        bool const attachment = disposition && starts_with_ci(trim(*disposition), "attachment");
        if (!attachment && is_pdf_response(entry.content_type, response.body)) {
            // A PDF opens in the viewer, as in every browser; one served as
            // an attachment is still a download. The viewer is the
            // reader's page, not the site's: the response's policies are
            // not its.
            std::string const name = download_file_name(disposition, response.final_url);
            entry.pdf = open_pdf(std::move(response.body), response.final_url, name);
            set_document(entry, pdf_viewer_page(*entry.pdf));
            entry.title = pdf_title(*entry.pdf);
            entry.csp_headers.clear();
            entry.csp_report_only_headers.clear();
            entry.cross_origin_headers.clear();
        } else if (attachment || !is_renderable_content_type(entry.content_type)) {
            download_status = receive_download(entry, response, disposition, referrer);
        } else {
            entry.bytes = std::move(response.body);
        }
        if (theme_adopted) {
            // A theme, and it is on: the page the reader chose it
            // from stays where it is — nothing was navigated to,
            // nothing was saved — and the themes page, if that is
            // the page, is drawn again to say which is on now.
            theme_adopted = false;
            tab.status = download_status;
            HistoryEntry const* const from = tab.current();
            if (from && from->url.scheme == "about" && from->url.serialize_path() == "themes") {
                themes_notice = download_status;
                // The same words, order and page as the reader had.
                if (std::optional<net::Url> const again = net::parse_url(gallery_address(gallery_query_of(from->url.query))))
                    queue(load.tab, *again, Mode::Replace);
            }
            refresh_hover();
            dirty.mark();
            return false;
        }
        return true;
    }

    // The end of every load: the entry goes into the tab's history and is
    // drawn, and the status line says how it went.
    void commit_loaded(Tab& tab, Pending const& load, HistoryEntry entry, std::string const& download_status,
        bool fell_back_to_http)
    {
        std::string status;
        if (!download_status.empty()) {
            status = download_status;
        } else if (!entry.error.empty()) {
            status = entry.error;
        } else if (fell_back_to_http) {
            status = "Loaded over plain HTTP: the site did not answer on HTTPS";
        } else {
            status = "Done";
            if (entry.status != 0 && entry.status != 200 && !entry.internal)
                status += " (HTTP " + std::to_string(entry.status) + ")";
            if (entry.from_cache)
                status += " (from cache)";
        }
        {
            Stopwatch const committing(profile.commit_ms);
            commit(tab, std::move(entry), load.mode);
        }
        tab.status = status;
        if (&tab == active_tab())
            sync_address();
        refresh_hover();
        dirty.mark();
    }

    // Whether a load begun on another thread has something to be taken up
    // with: its document has come, or what the parse will wait for has (or
    // has been waited on long enough).
    static bool navigation_ready(Navigating const& navigating)
    {
        if (!navigating.entry)
            return navigating.document && navigating.document->done();
        if (std::chrono::steady_clock::now() - navigating.waiting_since > std::chrono::seconds(4))
            return true;
        return std::all_of(navigating.blocking.begin(), navigating.blocking.end(),
            [](std::shared_ptr<net::FetchTicket> const& ticket) { return !ticket || ticket->done(); });
    }

    bool any_navigation_ready() const
    {
        return std::any_of(tabs.begin(), tabs.end(),
            [](Tab const& tab) { return tab.navigating && navigation_ready(*tab.navigating); });
    }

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
    bool advance_navigations()
    {
        for (std::size_t index = 0; index < tabs.size(); ++index) {
            Tab& tab = tabs[index];
            if (tab.navigating)
                scan_arriving(tab, *tab.navigating);
            if (!tab.navigating || !navigation_ready(*tab.navigating))
                continue;
            Navigating& navigating = *tab.navigating;
            Pending load = navigating.load;
            load.tab = index; // tabs may have come and gone since it began
            if (!navigating.entry) {
                net::FetchResult result = navigating.document->take();
                if (!result.response && load.https_first && !navigating.fell_back_to_http
                    && result.error.find("could not connect") != std::string::npos) {
                    // HTTPS-first: a host that does not answer on 443 gets one
                    // plain-HTTP try, and the address bar says so.
                    net::Url http = load.url;
                    http.scheme = "http";
                    if (std::shared_ptr<net::FetchTicket> retry
                        = loader.load_ahead(http, navigating.referrer, load.mode == Mode::Reload, tab.container)) {
                        navigating.first_error = result.error;
                        navigating.fell_back_to_http = true;
                        navigating.document = std::move(retry);
                        return true;
                    }
                }
                HistoryEntry entry;
                entry.url = load.url;
                entry.final_url = load.url;
                bool fell_back = false;
                entry.navigation_started = navigating.started;
                if (navigating.fell_back_to_http) {
                    if (result.response) {
                        entry.url.scheme = "http";
                        fell_back = true;
                    } else {
                        result.error = navigating.first_error; // what the reader asked for is what failed
                    }
                }
                std::string download_status;
                if (!take_response(tab, load, entry, result, navigating.referrer, download_status)) {
                    tab.navigating.reset();
                    return true;
                }
                bool const page = download_status.empty() && entry.error.empty() && !entry.bytes.empty()
                    && (entry.content_type.empty() || starts_with_ci(entry.content_type, "text/html")
                        || starts_with_ci(entry.content_type, "application/xhtml"));
                if (!page) {
                    tab.navigating.reset();
                    commit_loaded(tab, load, std::move(entry), download_status, fell_back);
                    return true;
                }
                // The page's policy as its headers state it, to ask ahead by.
                net::ContentSecurityPolicy policy(entry.final_url);
                for (std::string const& header : entry.csp_headers)
                    policy.add_header(header, false);
                policy.set_cross_origin_policies(entry.cross_origin_headers);
                navigating.blocking = ask_ahead_for_markup(tab, entry.final_url, bytes_view(entry.bytes), &policy);
                navigating.entry = std::move(entry);
                navigating.fell_back = fell_back;
                navigating.waiting_since = std::chrono::steady_clock::now();
                if (!navigation_ready(navigating))
                    return true;
            }
            HistoryEntry entry = std::move(*navigating.entry);
            bool const fell_back = navigating.fell_back;
            tab.navigating.reset();
            commit_loaded(tab, load, std::move(entry), {}, fell_back);
            return true;
        }
        return false;
    }

    // --- Navigation --------------------------------------------------------------

    void navigate(std::string const& typed_raw)
    {
        std::string const typed = trim(typed_raw);
        if (typed.empty())
            return;
        std::optional<net::Url> url = net::parse_url(typed);
        bool https_first = false;
        if (!url || !is_navigable_scheme(url->scheme)) {
            bool const host_like = typed.find(' ') == std::string::npos
                && (typed.find('.') != std::string::npos || starts_with_ci(typed, "localhost"));
            if (host_like)
                url = net::parse_url("https://" + typed);
            else
                url.reset();
            if (!url) {
                // No default search: a browser that sends what you type to a
                // search engine has made a deal on your behalf.
                std::optional<net::Url> const about = net::parse_url("about:blank");
                show_internal(error_page("That is not a web address",
                                  "Sashfold does not send what you type to a search engine. "
                                  "Type a URL, or a host name like example.org.",
                                  typed),
                    *about, "Not a web address: " + typed);
                return;
            }
            https_first = true;
        }
        queue(active, *url, Mode::Push, https_first);
    }

    void open(net::Url const& url)
    {
        Tab* const tab = active_tab();
        if (!tab)
            return;
        if (pages_in_engines) {
            ask(*tab, [url](Browser& shell) { shell.m_impl->open(url); });
            return;
        }
        HistoryEntry const* const current = tab->current();
        // A fragment on the current document scrolls; it does not reload.
        if (current && !current->internal && url.fragment
            && url.serialize(true) == current->final_url.serialize(true)) {
            // The page's own navigation to a fragment (HTML §7.4.2.3.3): its
            // URL moves and hashchange is fired, and its host hook makes the
            // history entry, the scroll and the address as below.
            if (tab->realm) {
                script_started = std::chrono::steady_clock::now();
                if (tab->realm->navigate(url))
                    return;
            }
            HistoryEntry copy = *current;
            copy.url = url;
            copy.final_url = url;
            copy.scroll_y = 0;
            tab->history.resize(tab->index + 1);
            tab->history.push_back(std::move(copy));
            tab->index = tab->history.size() - 1;
            scroll_to_fragment(*tab, *url.fragment);
            sync_address();
            dirty.mark();
            return;
        }
        queue(active, url, Mode::Push);
    }

    void go(int delta)
    {
        Tab* const tab = active_tab();
        if (!tab || tab->history.empty())
            return;
        if (pages_in_engines) {
            ask(*tab, [delta](Browser& shell) { shell.m_impl->go(delta); });
            refresh_hover();
            return;
        }
        auto const target = static_cast<std::ptrdiff_t>(tab->index) + delta;
        if (target < 0 || target >= static_cast<std::ptrdiff_t>(tab->history.size()))
            return;
        if (HistoryEntry* const entry = tab->current())
            entry->scroll_y = tab->scroll_y;
        tab->navigating.reset(); // a load on its way was for where the tab stood
        tab->index = static_cast<std::size_t>(target);
        if (HistoryEntry const* const entry = tab->current(); entry && (entry->unloaded || entry->pushed)) {
            // A restored entry, or one a script pushed: its page is fetched
            // now, in place.
            queue(index_of(*tab), entry->url, Mode::Replace);
            sync_address();
            return;
        }
        render(*tab);
        tab->status = "Done";
        sync_address();
        refresh_hover();
        dirty.mark();
    }

    void reload()
    {
        Tab* const tab = active_tab();
        HistoryEntry const* const entry = tab ? tab->current() : nullptr;
        if (!entry)
            return;
        queue(active, entry->url, Mode::Reload);
    }

    // A new tab opens on the new-tab page, the address bar empty and
    // focused: the blank entry becomes the page, in place. In a container
    // when one is named; the status line says which.
    void new_tab_in(std::string const& container)
    {
        blur_address();
        add_blank_tab(container);
        if (pages_in_engines)
            ask(tabs[active], [container](Browser& shell) { shell.m_impl->become_new_tab_page(container); });
        else
            become_new_tab_page(container);
        focus_address(false);
        refresh_hover();
    }

    // The blank tab in front becomes the new-tab page, in place.
    void become_new_tab_page(std::string const& container)
    {
        if (HistoryEntry* const entry = tabs[active].current()) {
            entry->url = *net::parse_url("about:newtab");
            entry->final_url = entry->url;
            entry->internal = true;
            render(tabs[active]);
            sync_address();
        }
        if (!container.empty())
            tabs[active].status = "New tab in the " + container + " container";
    }

    void new_tab() { new_tab_in({}); }

    // The pictures the theme's folder holds, as file: URLs in name order,
    // begun at the one whose turn it is: each new tab opens on the next
    // picture, and the page cycles from there.
    std::vector<std::string> new_tab_pictures()
    {
        std::vector<std::string> urls;
        if (theme.new_tab_backgrounds.empty())
            return urls;
        std::error_code error;
        std::vector<std::filesystem::path> files;
        for (std::filesystem::directory_entry const& entry :
            std::filesystem::directory_iterator(theme.new_tab_backgrounds, error)) {
            if (!entry.is_regular_file(error))
                continue;
            std::string extension = entry.path().extension().string();
            for (char& c : extension)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (extension == ".png" || extension == ".jpg" || extension == ".jpeg" || extension == ".gif"
                || extension == ".bmp" || extension == ".svg")
                files.push_back(entry.path());
        }
        if (files.empty())
            return urls;
        std::sort(files.begin(), files.end());
        // (Counted by the shell that keeps the tabs, whichever tab's page asks.)
        std::size_t const first = (engine_self ? engine_self->shell->new_tabs_opened : new_tabs_opened)++ % files.size();
        for (std::size_t i = 0; i < files.size(); ++i) {
            std::string generic = files[(first + i) % files.size()].generic_string();
            if (!generic.starts_with("/"))
                generic = "/" + generic; // file:///C:/... on Windows
            if (std::optional<net::Url> const url = net::parse_url("file://" + generic))
                urls.push_back(url->serialize());
        }
        return urls;
    }

    // The new-tab page as of this moment: the local time, the date in
    // words, the theme's colors and its pictures.
    std::string new_tab_document()
    {
        static constexpr char const* weekdays[]
            = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
        static constexpr char const* months[] = { "January", "February", "March", "April", "May", "June", "July",
            "August", "September", "October", "November", "December" };
        WallTime const now = wall_clock ? wall_clock() : local_now();
        NewTabPage page;
        page.hour = std::clamp(now.hour, 0, 23);
        page.minute = std::clamp(now.minute, 0, 59);
        page.next_minute_ms = (60 - std::clamp(now.second, 0, 59)) * 1000;
        page.date = std::string(weekdays[std::clamp(now.weekday, 0, 6)]) + ", " + std::to_string(now.day) + " "
            + months[std::clamp(now.month, 1, 12) - 1];
        page.pictures = new_tab_pictures();
        page.rotate_ms = theme.new_tab_rotate_ms;
        // The page's own colors where the theme names them, the chrome's
        // where it does not; a background named alone is that color flat.
        page.background = theme.new_tab_background.value_or(theme.chrome_background);
        page.background_end = theme.new_tab_background_end.value_or(
            theme.new_tab_background ? *theme.new_tab_background
                                     : mix(theme.tab_active_background, theme.accent, 0.35f));
        page.text = theme.new_tab_text.value_or(theme.chrome_text);
        page.text_muted = theme.new_tab_text_muted.value_or(theme.chrome_text_muted);
        return new_tab_page(page);
    }

    // A tab with somewhere to come back to: one that never left the blank
    // page or the new-tab page is not kept, as no browser keeps it.
    static bool worth_reopening(Tab const& tab)
    {
        return std::any_of(tab.history.begin(), tab.history.end(), [](HistoryEntry const& entry) {
            return !is_about_blank(entry.url) && !is_about_newtab(entry.url);
        });
    }

    // The tab about to close goes on the stack of those that can come back,
    // and the oldest falls off the far end.
    void remember_closed(std::size_t index)
    {
        Tab& tab = tabs[index];
        if (!worth_reopening(tab))
            return;
        std::shared_ptr<KeptHistory> left;
        if (pages_in_engines) {
            tab.history = history_with_pages(tab); // the pages' bytes are the engine's
            if (tab.engine && tab.engine->threaded) {
                left = std::make_shared<KeptHistory>();
                std::lock_guard<std::mutex> const lock(tab.engine->mutex);
                tab.engine->leave_history = left;
            }
        } else if (HistoryEntry* const entry = tab.current()) {
            entry->scroll_y = tab.scroll_y;
        }
        closed_tabs.push_back(ClosedTab { std::move(tab.history), tab.index, tab.container, index,
            std::move(tab.favicon), std::move(tab.favicon_key), tab.pinned, std::move(left) });
        tab.history.clear();
        if (closed_tabs.size() > closed_tabs_kept)
            closed_tabs.erase(closed_tabs.begin());
    }

    // The tab closed last comes back where it stood, in front, with its
    // history and the place it had scrolled to; its page is drawn from the
    // bytes kept, or fetched when a session brought it over without them.
    void reopen_closed_tab()
    {
        if (closed_tabs.empty())
            return;
        ClosedTab closed = std::move(closed_tabs.back());
        closed_tabs.pop_back();
        if (closed.history.empty())
            return;
        if (closed.left) {
            // With its pages, when its engine has ended and left them.
            std::lock_guard<std::mutex> const lock(closed.left->mutex);
            if (closed.left->ready && closed.left->history.size() == closed.history.size())
                closed.history = std::move(closed.left->history);
        }
        blur_address();
        Tab tab;
        tab.history = std::move(closed.history);
        tab.index = std::min(closed.index, tab.history.size() - 1);
        tab.container = std::move(closed.container);
        tab.favicon = std::move(closed.favicon);
        tab.favicon_key = std::move(closed.favicon_key);
        tab.scroll_y = tab.history[tab.index].scroll_y;
        // Pinned as it was, and so among the pinned tabs — or after them.
        tab.pinned = closed.pinned;
        closed.position = closed.pinned ? std::min(closed.position, pinned_count())
                                        : std::max(closed.position, pinned_count());
        std::size_t const at = insert_tab(closed.position, std::move(tab), true);
        show_kept(at);
    }

    // A tab beside the one it copies, in front, with the same history at the
    // same place, in the same container; nothing is fetched for it.
    void duplicate_tab(std::size_t index)
    {
        if (index >= tabs.size())
            return;
        blur_address();
        Tab& from = tabs[index];
        Tab tab;
        tab.history = history_with_pages(from);
        tab.index = from.index;
        tab.container = from.container;
        tab.favicon = from.favicon; // the same picture, shared
        tab.favicon_key = from.favicon_key;
        tab.pinned = from.pinned; // a pinned tab's copy stands beside it, pinned
        if (pages_in_engines) {
            // Where the page stands is what its engine's entry says.
            if (HistoryEntry const* const entry = tab.current())
                tab.scroll_y = entry->scroll_y;
        } else {
            if (HistoryEntry* const entry = tab.current())
                entry->scroll_y = from.scroll_y;
            tab.scroll_y = from.scroll_y;
        }
        std::size_t const at = insert_tab(index + 1, std::move(tab), true);
        show_kept(at);
    }

    // --- Pinned tabs ----------------------------------------------------------------

    // How many tabs are pinned: they are the strip's first, in a row.
    std::size_t pinned_count() const
    {
        std::size_t count = 0;
        while (count < tabs.size() && tabs[count].pinned)
            ++count;
        return count;
    }

    // A tab taken from one place in the strip to another, the tabs between
    // moving over by one. Whatever names a tab by where it stands — a load
    // under way, a window asked for, the tab in front — follows its tab.
    void move_tab(std::size_t from, std::size_t to)
    {
        if (from >= tabs.size() || to >= tabs.size() || from == to)
            return;
        close_menus(); // a tab's menu names its tab by where it stood
        auto const moved = [from, to](std::size_t index) {
            if (index == from)
                return to;
            if (from < to && index > from && index <= to)
                return index - 1;
            if (to < from && index >= to && index < from)
                return index + 1;
            return index;
        };
        if (from < to)
            std::rotate(tabs.begin() + static_cast<std::ptrdiff_t>(from), tabs.begin() + static_cast<std::ptrdiff_t>(from) + 1,
                tabs.begin() + static_cast<std::ptrdiff_t>(to) + 1);
        else
            std::rotate(tabs.begin() + static_cast<std::ptrdiff_t>(to), tabs.begin() + static_cast<std::ptrdiff_t>(from),
                tabs.begin() + static_cast<std::ptrdiff_t>(from) + 1);
        for (Pending& load : pending)
            load.tab = moved(load.tab);
        for (PendingWindow& window : pending_windows)
            window.opener = moved(window.opener);
        active = moved(active);
        opened_beside = 0;
        refresh_hover();
        dirty.mark();
    }

    // Pinning takes a tab to the end of the pinned tabs, unpinning to the
    // first place after them: where both browsers put it.
    void set_pinned(std::size_t index, bool pinned)
    {
        if (index >= tabs.size() || tabs[index].pinned == pinned)
            return;
        std::size_t const row = pinned_count();
        tabs[index].pinned = pinned;
        move_tab(index, pinned ? row : row - 1);
        close_menus();
        dirty.mark();
    }

    // A tab whose history came with it is shown from what it holds.
    void show_kept(std::size_t index)
    {
        Tab& tab = tabs[index];
        if (pages_in_engines) {
            // Its engine, made with the history the tab came with, shows it.
            ask(tab, [](Browser& shell) { shell.m_impl->show_kept(0); });
            sync_address();
            refresh_hover();
            dirty.mark();
            return;
        }
        HistoryEntry const* const entry = tab.current();
        if (entry && entry->unloaded) {
            ensure_loaded(index);
        } else {
            render(tab); // at the place its entry had scrolled to
            tab.status = "Done";
        }
        sync_address();
        refresh_hover();
        dirty.mark();
    }

    void close_tab(std::size_t index)
    {
        if (index >= tabs.size())
            return;
        // Its opener sees it closed; the windows it opened see their opener gone.
        if (tabs[index].opener_link)
            bindings::opened_window_closed(*tabs[index].opener_link);
        for (std::shared_ptr<bindings::OpenerLink> const& link : tabs[index].opened_links)
            bindings::opener_window_closed(*link);
        close_menus();
        remember_closed(index);
        opened_beside = 0;
        // Its notices have no one left to tell: they are taken down.
        if (notifier) {
            for (auto it = shown_notices.begin(); it != shown_notices.end();) {
                if (tab_of_notice(it->second) == &tabs[index]) {
                    notifier->close(it->first);
                    it = shown_notices.erase(it);
                } else {
                    ++it;
                }
            }
        }
        // Its security key requests end now, whenever its page's realm does.
        security_keys->cancel_owner(key_owner(tabs[index]));
        if (pages_in_engines) {
            if (tabs[index].page_fullscreen)
                window_request = Browser::WindowRequest::ExitFullscreen;
            retire(tabs[index]);
        }
        tabs.erase(tabs.begin() + static_cast<std::ptrdiff_t>(index));
        for (Pending& load : pending) {
            if (load.tab > index)
                --load.tab;
        }
        pending.erase(std::remove_if(pending.begin(), pending.end(),
                          [&](Pending const& load) { return load.tab == index; }),
            pending.end());
        for (PendingWindow& window : pending_windows) {
            if (window.opener > index)
                --window.opener;
        }
        if (tabs.empty()) {
            add_blank_tab();
            focus_address(false);
        } else if (active > index) {
            --active; // the active tab shifted left
        } else if (active >= tabs.size()) {
            active = tabs.size() - 1; // closed the active, last tab
        }
        // Closing the active tab elsewhere activates its right-hand neighbour,
        // which now sits at the same index.
        blur_address();
        sync_address();
        refresh_hover();
        dirty.mark();
    }

    void select_tab(std::size_t index)
    {
        if (index >= tabs.size())
            return;
        if (index != active)
            leave_fullscreen(); // another tab comes forward with its chrome
        if (index != active)
            opened_beside = 0; // what another tab opens stands beside that tab
        active = index;
        tell_shown();
        ensure_loaded(index); // a restored tab fetches its page now
        ensure_fresh(tabs[index]); // its scripts may have run while another tab showed
        blur_address();
        sync_address();
        if (find_open)
            update_matches(tabs[index]); // the query may have changed while another tab showed
        refresh_hover();
        dirty.mark();
    }

    // --- Bookmarks ----------------------------------------------------------------

    // Whether the bar is shown: when it holds something, and the reader's
    // setting for it says so — always, never, or on the new-tab page alone.
    bool bookmarks_bar_shown() const
    {
        if (bookmarks.bar().children.empty())
            return false;
        switch (bookmarks.bar_mode()) {
        case BookmarksBarMode::Always: return true;
        case BookmarksBarMode::Never: return false;
        case BookmarksBarMode::NewTab: {
            Tab const* const tab = active_tab();
            return tab && tab->current() && is_about_newtab(tab->current()->url);
        }
        }
        return false;
    }

    // What a bookmark is called on the bar and in a menu.
    static std::string bookmark_label(BookmarkNode const& node)
    {
        return !node.title.empty() ? node.title : node.folder ? std::string("(no name)") : node.url;
    }

    // How wide each of the bar's bookmarks is — its icon, its title up to
    // the widest a bookmark may be, the room about them — measured when the
    // bookmarks, the scale or the theme change, not at every layout.
    std::vector<int> const& bookmark_widths() const
    {
        if (bookmark_widths_at != bookmarks.changes() || bookmark_widths_scale != scale) {
            Theme const& t = theme;
            bookmark_widths_kept.clear();
            for (BookmarkNode const& node : bookmarks.bar().children) {
                int const words = static_cast<int>(text_width(decode_utf8(bookmark_label(node)), t.font_size) + 0.999f);
                int const wanted = t.padding + t.tab_icon_size + t.padding + words + t.padding;
                bookmark_widths_kept.push_back(std::clamp(wanted, 2 * t.padding + t.tab_icon_size, std::max(2 * t.padding + t.tab_icon_size, t.bookmark_max_width)));
            }
            bookmark_widths_at = bookmarks.changes();
            bookmark_widths_scale = scale;
        }
        return bookmark_widths_kept;
    }

    // A bookmark's icon, decoded once for as long as the bookmarks stand.
    std::shared_ptr<Bitmap const> bookmark_icon(BookmarkNode const& node) const
    {
        if (bookmark_icons_at != bookmarks.changes()) {
            bookmark_icons.clear();
            bookmark_icons_at = bookmarks.changes();
        }
        if (node.icon.empty())
            return nullptr;
        auto const found = bookmark_icons.find(node.id);
        if (found != bookmark_icons.end())
            return found->second;
        std::shared_ptr<Bitmap const> icon;
        if (node.icon.size() <= max_icon_bytes) {
            std::vector<std::uint8_t> const bytes(node.icon.begin(), node.icon.end());
            if (std::optional<Bitmap> decoded = decode_image_bytes(bytes, theme.tab_icon_size))
                icon = std::make_shared<Bitmap const>(std::move(*decoded));
        }
        bookmark_icons.emplace(node.id, icon);
        return icon;
    }

    // The page in front, when it is one a bookmark can stand for: not the
    // page the shell draws for an address that failed.
    HistoryEntry const* bookmarkable_entry() const
    {
        Tab const* const tab = active_tab();
        HistoryEntry const* const entry = tab ? tab->current() : nullptr;
        return entry && entry->error.empty() ? entry : nullptr;
    }
    bool can_bookmark_page() const { return bookmarkable_entry() != nullptr; }
    bool page_bookmarked() const
    {
        HistoryEntry const* const entry = bookmarkable_entry();
        return entry && bookmarks.find_url(entry->final_url.serialize()) != nullptr;
    }

    // Ctrl+D and the star: onto the bar, as both of those browsers put a new
    // bookmark, under the page's title and with its icon; a page already
    // bookmarked has the bookmark taken away.
    void bookmark_page()
    {
        Tab* const tab = active_tab();
        HistoryEntry const* const entry = bookmarkable_entry();
        if (!tab || !entry)
            return;
        std::string const where = entry->final_url.serialize();
        if (BookmarkNode const* const marked = bookmarks.find_url(where)) {
            bookmarks.remove(marked->id);
            say_status(*tab, "Bookmark removed");
        } else {
            auto const now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            std::uint64_t const made = bookmarks.add_bookmark(Bookmarks::bar_id, tab_title(*tab), where, static_cast<std::int64_t>(now));
            if (made != 0 && tab->favicon) {
                std::vector<std::uint8_t> const png = encode_png(*tab->favicon);
                bookmarks.set_icon(made, std::string(png.begin(), png.end()));
            }
            say_status(*tab, "Bookmarked: it is on the bookmarks bar");
        }
        refresh_hover();
        dirty.mark();
    }

    // Ctrl+Shift+B: shown, or not at all. (On the new-tab page alone is the
    // page's own choice, under Manage bookmarks.)
    void toggle_bookmarks_bar()
    {
        bookmarks.set_bar_mode(bookmarks.bar_mode() == BookmarksBarMode::Never ? BookmarksBarMode::Always : BookmarksBarMode::Never);
        if (Tab* const tab = active_tab()) {
            say_status(*tab, bookmarks.bar_mode() == BookmarksBarMode::Never ? "The bookmarks bar is hidden"
                    : bookmarks.bar().children.empty()                       ? "The bookmarks bar is shown once it holds a bookmark (Ctrl+D)"
                                                                             : "The bookmarks bar is shown");
        }
        refresh_hover();
        dirty.mark();
    }

    void open_bookmark(std::uint64_t id, bool in_a_tab_of_its_own)
    {
        BookmarkNode const* const node = bookmarks.find(id);
        std::optional<net::Url> const url = node && !node->folder ? net::parse_url(node->url) : std::nullopt;
        if (!url)
            return;
        if (in_a_tab_of_its_own)
            open_in_new_tab(*url);
        else
            open(*url);
    }

    // A folder's bookmarks as a menu's rows, its folders as submenus. What a
    // row does is settled by the bookmark's id, not by a pointer into the
    // tree, which may have changed by the choosing.
    std::vector<MenuItem> bookmark_menu_items(std::vector<BookmarkNode> const& nodes, std::size_t from)
    {
        std::vector<MenuItem> items;
        for (std::size_t i = from; i < nodes.size(); ++i) {
            BookmarkNode const& node = nodes[i];
            std::string label = bookmark_label(node);
            if (label.size() > 60)
                label = label.substr(0, 57) + "...";
            if (node.folder) {
                MenuItem folder = menu_item(std::move(label), {}, {});
                folder.children = bookmark_menu_items(node.children, 0);
                if (folder.children.empty())
                    folder.children.push_back(menu_item("Empty", {}, {}, false));
                items.push_back(std::move(folder));
            } else {
                items.push_back(menu_item(std::move(label), {}, [this, id = node.id] { open_bookmark(id, false); }));
            }
        }
        return items;
    }

    // A press on the bar: a bookmark opens — in a tab of its own for the
    // middle button or with Ctrl — a folder drops its menu under itself, and
    // the chevrons drop the bookmarks that did not fit.
    void press_bookmark_under(Hover what, std::size_t index, int button)
    {
        ChromeLayout const c = layout_chrome();
        if (what == Hover::BookmarksOverflow) {
            if (c.bookmarks_overflow.is_empty())
                return;
            open_menu(bookmark_menu_items(bookmarks.bar().children, c.bookmark_items.size()), c.bookmarks_overflow.right(),
                c.bookmarks_overflow.bottom(), true);
            return;
        }
        if (index >= c.bookmark_ids.size())
            return;
        BookmarkNode const* const node = bookmarks.find(c.bookmark_ids[index]);
        if (!node)
            return;
        if (node->folder) {
            std::vector<MenuItem> items = bookmark_menu_items(node->children, 0);
            if (items.empty())
                items.push_back(menu_item("Empty", {}, {}, false));
            open_menu(std::move(items), c.bookmark_items[index].x, c.bookmark_items[index].bottom());
            return;
        }
        open_bookmark(node->id, button == 2);
    }

    // The menu of one bookmark on the bar.
    void open_bookmark_menu(std::size_t index, int x, int y)
    {
        ChromeLayout const c = layout_chrome();
        if (index >= c.bookmark_ids.size())
            return;
        std::uint64_t const id = c.bookmark_ids[index];
        BookmarkNode const* const node = bookmarks.find(id);
        if (!node)
            return;
        std::vector<MenuItem> items;
        if (!node->folder) {
            items.push_back(menu_item("Open", {}, [this, id] { open_bookmark(id, false); }));
            items.push_back(menu_item("Open in new tab", {}, [this, id] { open_bookmark(id, true); }));
            items.push_back({});
        }
        items.push_back(menu_item("Edit\xe2\x80\xa6", {}, [this, id] { open_bookmarks_page(id); }));
        items.push_back(menu_item("Remove", {}, [this, id] {
            bookmarks.remove(id);
            refresh_hover();
            dirty.mark();
        }));
        items.push_back({});
        items.push_back(menu_item("Manage bookmarks", "Ctrl+Shift+O", [this] { open_bookmarks_page(); }));
        open_menu(std::move(items), x + 1, y + 1);
    }

    // The menu of the bar itself, and of the star.
    void open_bookmarks_bar_menu(int x, int y)
    {
        std::vector<MenuItem> items;
        items.push_back(menu_item(page_bookmarked() ? "Remove this page's bookmark" : "Bookmark this page", "Ctrl+D",
            [this] { bookmark_page(); }, can_bookmark_page()));
        items.push_back({});
        auto const mode = [&](char const* label, BookmarksBarMode which) {
            MenuItem item = menu_item(label, {}, [this, which] {
                bookmarks.set_bar_mode(which);
                refresh_hover();
                dirty.mark();
            });
            item.checked = bookmarks.bar_mode() == which;
            return item;
        };
        items.push_back(mode("Always show the bar", BookmarksBarMode::Always));
        items.push_back(mode("Show it on the new-tab page only", BookmarksBarMode::NewTab));
        items.push_back(mode("Never show it", BookmarksBarMode::Never));
        items.push_back({});
        items.push_back(menu_item("Manage bookmarks", "Ctrl+Shift+O", [this] { open_bookmarks_page(); }));
        open_menu(std::move(items), x + 1, y + 1);
    }

    // about:bookmarks, in the tab that already shows it when one does; with
    // an id, the form for that bookmark.
    void open_bookmarks_page(std::optional<std::uint64_t> editing = std::nullopt)
    {
        std::optional<net::Url> const page
            = net::parse_url(editing ? "about:bookmarks?edit=" + std::to_string(*editing) : std::string("about:bookmarks"));
        if (!page)
            return;
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            HistoryEntry const* const entry = tabs[i].current();
            if (entry && entry->url.scheme == "about" && entry->url.serialize_path() == "bookmarks") {
                select_tab(i);
                queue(i, *page, Mode::Replace);
                return;
            }
        }
        Tab const* const from = active_tab();
        open_tab_beside(from ? from->container : std::string(), *page, active, true);
    }

    // YYYY-MM-DD, by the shell's own clock: what a bookmarks file written out
    // and a copy kept before a restore are named by.
    std::string today() const
    {
        WallTime const now = wall_clock ? wall_clock() : local_now();
        char text[16];
        std::snprintf(text, sizeof text, "%04d-%02d-%02d", now.year % 10000, now.month % 100, now.day % 100);
        return text;
    }

    // The page about them (ui/BookmarksPage.h), drawn as the tree stands once
    // what its address asks has been done: to the tree itself, to the tabs —
    // a folder opened all at once — and to this machine's files — bookmarks
    // brought in from another browser or a bookmarks file, written out,
    // a dated copy put back. Only what was asked from the page itself is done
    // (Pending::own_page); from anywhere else the address is only looked at.
    // An address that did something is not one to come back to: the entry
    // keeps the address of the view.
    std::string bookmarks_document(net::Url const& url, HistoryEntry& entry, std::size_t tab_index, bool own_page)
    {
        BookmarksRequest request = bookmarks_request_of(url.query);
        // An address that asks for something to be done is not one to come
        // back to, whether it was done or, asked from elsewhere, was not.
        bool const asked = request.acts();
        if (!own_page && request.acts()) {
            BookmarksRequest looked_at;
            looked_at.in = request.in;
            looked_at.search = request.search;
            looked_at.transfer = request.transfer;
            request = std::move(looked_at);
        }
        BookmarksNotice notice;
        notice.words = std::move(bookmarks_notice);
        bookmarks_notice.clear();

        // A removal can be taken back, from the notice that tells of it.
        if (std::string said = apply_bookmarks_request(request, bookmarks); !said.empty()) {
            notice.words = std::move(said);
            if (request.remove && bookmarks.can_undo_remove()) {
                std::string const back = bookmarks_view_address(request);
                notice.link_words = "Undo";
                notice.link_address = back + (back.find('?') == std::string::npos ? "?" : "&") + "undo=1";
            }
        }

        if (request.open_all) {
            BookmarkNode const* const folder = bookmarks.find(*request.open_all);
            std::size_t opened = 0;
            std::string const container = tab_index < tabs.size() ? tabs[tab_index].container : std::string();
            // Behind the page, in the folder's order; never more than thirty.
            for (std::size_t i = 0; folder && folder->folder && i < folder->children.size() && opened < 30; ++i) {
                BookmarkNode const& child = folder->children[i];
                std::optional<net::Url> const where = child.folder ? std::nullopt : net::parse_url(child.url);
                if (!where)
                    continue;
                pending_windows.push_back(PendingWindow { container, *where, tab_index, false, nullptr });
                ++opened;
            }
            notice.words = opened == 0 ? "There is no bookmark in that folder to open."
                                       : "Opened " + std::to_string(opened) + (opened == 1 ? " bookmark in a tab." : " bookmarks in tabs.");
        }

        BookmarksSurroundings surroundings;
        bool const looks_around = request.transfer || request.import_from || request.restore;
        if (looks_around) {
            if (!bookmark_sources_home.empty())
                surroundings.sources = find_bookmark_sources(bookmark_sources_home, downloads_directory);
            surroundings.backups = list_bookmark_backups(bookmark_backups_directory);
        }

        auto const brought_in = [](std::optional<std::size_t> came, std::string const& from) {
            if (!came)
                return "That cannot be read as bookmarks: " + from;
            if (*came == 0)
                return "No bookmarks were found in " + from + ".";
            return "Brought in " + std::to_string(*came) + (*came == 1 ? " bookmark from " : " bookmarks from ") + from + ".";
        };
        if (request.import_from) {
            // Only a source this machine was just found to hold: the key is a
            // path, and no other path is read for the asking.
            auto const found = std::find_if(surroundings.sources.begin(), surroundings.sources.end(),
                [&](BookmarkSource const& source) { return source.key == *request.import_from; });
            if (found == surroundings.sources.end()) {
                notice.words = "That is not among the places found on this machine.";
            } else {
                notice.words = brought_in(import_bookmark_source(found->key, bookmarks),
                    found->browser.empty() ? found->detail : found->browser + " (" + found->detail + ")");
            }
        }
        if (request.import_path) {
            std::string const path = trim(*request.import_path);
            notice.words = path.empty() ? std::string("Name the bookmarks file to bring in, by its full path.")
                                        : brought_in(import_bookmark_source(path, bookmarks), path);
        }
        if (request.export_file) {
            std::string const html = bookmarks.to_netscape_html();
            DownloadResult const saved = save_download(downloads_directory, "bookmarks-" + today() + ".html",
                std::vector<std::uint8_t>(html.begin(), html.end()), url, "");
            notice.words = saved.error.empty() ? "Written out as " + saved.file_name + " in " + downloads_directory + "."
                                               : "The bookmarks file could not be written: " + saved.error;
        }
        if (request.restore) {
            auto const found = std::find_if(surroundings.backups.begin(), surroundings.backups.end(),
                [&](BookmarkBackup const& backup) { return backup.key == *request.restore; });
            std::optional<std::string> const text
                = found == surroundings.backups.end() ? std::nullopt : read_bookmark_backup(bookmark_backups_directory, found->key);
            std::optional<Bookmarks> held = text ? Bookmarks::from_json(*text) : std::nullopt;
            if (!held) {
                notice.words = "That copy cannot be read.";
                request.restore.reset();
            } else if (request.sure) {
                // What stands now is kept first, so that this can be taken back.
                if (!keep_bookmarks_before_restore(bookmark_backups_directory, bookmarks.to_json(), today())) {
                    notice.words = "Nothing was put back: the bookmarks as they stand could not be copied first.";
                } else {
                    bookmarks.replace_with(std::move(*held));
                    notice.words = "Put back the bookmarks of " + found->when
                        + ". As they stood until now, they are kept among the copies below.";
                    surroundings.backups = list_bookmark_backups(bookmark_backups_directory);
                }
                request.restore.reset();
            }
            // Not yet sure: the page asks, with the copy named.
        }

        if (asked) {
            if (std::optional<net::Url> const view = net::parse_url(bookmarks_view_address(request))) {
                entry.url = *view;
                entry.final_url = *view;
            }
        }
        refresh_hover();
        dirty.mark();
        return bookmarks_page(bookmarks, request, notice, surroundings);
    }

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
    static dom::Element const* target_at(layout::Fragment const& root, float px, float py, css::StyleMap const& styles)
    {
        // A point on an inline <svg> lands on the shape under it.
        std::optional<paint::PointHit> const hit = paint::hit_test(root, px, py, [&styles](dom::Element const& element) -> css::ComputedStyle const* {
            auto const it = styles.find(&element);
            return it == styles.end() ? nullptr : &it->second;
        });
        return hit ? hit->element : nullptr;
    }

    // The first control inside a node, in tree order.
    static dom::Element const* first_control_within(dom::Node const& node)
    {
        for (dom::Node const* child : node.children()) {
            if (!child->is_element())
                continue;
            auto const& element = static_cast<dom::Element const&>(*child);
            if (layout::is_control(element))
                return &element;
            if (dom::Element const* const found = first_control_within(element))
                return found;
        }
        return nullptr;
    }

    // The page coordinates of a window point inside the content area.
    std::optional<std::pair<float, float>> page_point(int x, int y) const
    {
        ChromeLayout const c = layout_chrome();
        Tab const* const tab = active_tab();
        if (!tab || !tab->document || !c.content.contains(x, y))
            return std::nullopt;
        return std::pair<float, float> { static_cast<float>(x - c.content.x),
            static_cast<float>(y - c.content.y + tab->scroll_y) };
    }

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
    std::optional<PageHit> page_hit(int x, int y)
    {
        Tab* const tab = active_tab();
        if (!tab || !tab->document)
            return std::nullopt;
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        if (!point)
            return std::nullopt;
        std::vector<FrameStep> const chain = frames_at(*tab, point->first, point->second);
        FrameView* const view = chain.empty() ? nullptr : chain.back().view;
        bindings::Realm* const realm = view ? view->realm : tab->realm.get();
        if (!realm)
            return std::nullopt;
        layout::Fragment const& root = view ? view->layout.root : tab->layout.root;
        float const px = view ? chain.back().x : point->first;
        float const py = view ? chain.back().y : point->second;
        dom::Element const* const target = target_at(root, px, py, view ? view->styles : tab->styles);
        if (!target)
            return std::nullopt;
        ChromeLayout const chrome = layout_chrome();
        PageHit hit;
        hit.tab = tab;
        hit.view = view;
        hit.realm = realm;
        hit.element = const_cast<dom::Element*>(target);
        hit.init.client_x = static_cast<int>(std::lround(to_css_px(view ? px : static_cast<float>(x - chrome.content.x))));
        hit.init.client_y = static_cast<int>(std::lround(to_css_px(view ? py - static_cast<float>(view->scroll_y) : static_cast<float>(y - chrome.content.y))));
        return hit;
    }

    // The page hears where the pointer is (Realm::pointer_moved): the
    // element under it, or none when it is off the page; a realm the
    // pointer left (another frame's) hears that first. Only the engine of
    // a page does this; a shell that keeps the chrome alone forwards the
    // point to the engine (update_hover).
    void tell_page_pointer(int x, int y)
    {
        if (pages_in_engines)
            return;
        Tab* const tab = active_tab();
        if (!tab || !tab->document)
            return;
        bool const moved = x != pointer_sent_x || y != pointer_sent_y;
        pointer_sent_x = x;
        pointer_sent_y = y;
        if (moved)
            hover_media_controls(*tab, hover == Hover::Content ? page_point(x, y) : std::nullopt);
        std::optional<PageHit> const hit = hover == Hover::Content ? page_hit(x, y) : std::nullopt;
        bindings::Realm* const realm = hit ? hit->realm : nullptr;
        // SASHFOLD_POINTER_TRACE=1: which element the page is told the
        // pointer is over, each time that changes — the instrument for a
        // page that does not react to the pointer.
        static bool const trace = [] { char const* const set = std::getenv("SASHFOLD_POINTER_TRACE"); return set != nullptr && set[0] == '1'; }();
        if (trace && (hit ? hit->element : nullptr) != pointer_traced) {
            pointer_traced = hit ? hit->element : nullptr;
            std::string name = "nothing";
            if (pointer_traced != nullptr) {
                name = pointer_traced->local_name();
                if (dom::Attr const* const id = pointer_traced->find_attribute("id"))
                    name += "#" + id->value;
                if (dom::Attr const* const classes = pointer_traced->find_attribute("class"))
                    name += "." + classes->value.substr(0, 60);
            }
            std::cerr << "pointer: " << trace_stamp() << "over " << name << " at " << x << "," << y << (hit ? " client " + std::to_string(hit->init.client_x) + "," + std::to_string(hit->init.client_y) : std::string()) << "\n";
        }
        if (pointer_realm != nullptr && pointer_realm != realm && realm_alive(*tab, pointer_realm))
            pointer_realm->pointer_moved(nullptr, bindings::MouseInit {}, false);
        pointer_realm = realm;
        if (realm != nullptr)
            realm->pointer_moved(hit->element, hit->init, moved);
    }

    // Whether a realm the pointer or a press was told of is still a
    // document's of this tab: the page's own, or one of its frames'.
    static bool realm_in_frames(DrawnFrames const& frames, bindings::Realm const* realm)
    {
        for (auto const& [element, drawn] : frames) {
            if (drawn.view && (drawn.view->realm == realm || realm_in_frames(drawn.view->frames, realm)))
                return true;
        }
        return false;
    }
    static bool realm_alive(Tab const& tab, bindings::Realm const* realm)
    {
        return realm != nullptr && (tab.realm.get() == realm || realm_in_frames(tab.frames, realm));
    }

    // The control under a window point: its own box, or the control a
    // <label> whose text was hit stands for.
    dom::Element const* control_at(int x, int y)
    {
        Tab* const tab = active_tab();
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        if (!tab || !point)
            return nullptr;
        // In a frame, the frame's document and its layout answer.
        std::vector<FrameStep> const chain = frames_at(*tab, point->first, point->second);
        layout::Fragment const& root = chain.empty() ? tab->layout.root : chain.back().view->layout.root;
        dom::Document const& document = chain.empty() ? *tab->document : *chain.back().view->document;
        float const px = chain.empty() ? point->first : chain.back().x;
        float const py = chain.empty() ? point->second : chain.back().y;
        // Whatever is uppermost there, the control it belongs to answers: a
        // button hit on the words of a span inside it is still the button.
        dom::Element const* const hit = target_at(root, px, py, chain.empty() ? tab->styles : chain.back().view->styles);
        for (dom::Node const* node = hit; node; node = node->parent()) {
            if (!node->is_element())
                continue;
            auto const& element = static_cast<dom::Element const&>(*node);
            if (layout::is_control(element))
                return &element;
            if (!element.is_html("label"))
                continue;
            if (dom::Attr const* const target = element.find_attribute("for")) {
                dom::Element const* const named = element_by_id(document, target->value);
                return named && layout::is_control(*named) ? named : nullptr;
            }
            return first_control_within(element);
        }
        return nullptr;
    }

    // What the page asks the pointer to look like at a window point (CSS UI
    // 4 `cursor`): the computed keyword of what is uppermost there, a
    // frame's document answering for a point inside it, and whether that
    // is a line's words, which `auto` shows an I-beam over.
    struct CursorAsk {
        css::Cursor keyword = css::Cursor::Auto;
        bool over_words = false;
    };
    CursorAsk cursor_ask_at(int x, int y)
    {
        Tab* const tab = active_tab();
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        if (!tab || !tab->document || !point)
            return {};
        std::vector<FrameStep> const chain = frames_at(*tab, point->first, point->second);
        layout::Fragment const& root = chain.empty() ? tab->layout.root : chain.back().view->layout.root;
        css::StyleMap const& styles = chain.empty() ? tab->styles : chain.back().view->styles;
        std::optional<paint::PointHit> const hit = paint::hit_test(root, chain.empty() ? point->first : chain.back().x,
            chain.empty() ? point->second : chain.back().y, [&styles](dom::Element const& element) -> css::ComputedStyle const* {
                auto const it = styles.find(&element);
                return it == styles.end() ? nullptr : &it->second;
            });
        CursorAsk ask;
        if (!hit || !hit->element)
            return ask;
        bool selectable = true;
        if (auto const it = styles.find(hit->element); it != styles.end()) {
            ask.keyword = it->second.cursor;
            selectable = it->second.selectable();
        }
        // Words that cannot be selected (user-select: none) are not given an
        // I-beam, as in the other engines.
        ask.over_words = hit->part == paint::PointHit::Part::Words && selectable;
        return ask;
    }

    // Whether what is uppermost at a point of a document is content the page
    // made unselectable (user-select: none, css-ui-4 §6.1): a press there
    // begins no selection.
    static bool unselectable_at(layout::Fragment const& root, css::StyleMap const& styles, float x, float y)
    {
        std::optional<paint::PointHit> const hit = paint::hit_test(root, x, y,
            [&styles](dom::Element const& element) -> css::ComputedStyle const* {
                auto const it = styles.find(&element);
                return it == styles.end() ? nullptr : &it->second;
            });
        if (!hit || !hit->element)
            return false;
        auto const it = styles.find(hit->element);
        return it != styles.end() && !it->second.selectable();
    }

    // The window's shape for a keyword other than auto.
    static platform::Cursor shape_of(css::Cursor keyword)
    {
        using P = platform::Cursor;
        // In the order of css::Cursor.
        static constexpr P shapes[] = { P::Arrow, P::Arrow, P::None, P::ContextMenu, P::Help, P::Hand, P::Progress, P::Wait,
            P::Cell, P::Crosshair, P::Text, P::VerticalText, P::DragLink, P::DragCopy, P::DragMove, P::NoDrop, P::NotAllowed,
            P::Grab, P::Grabbing, P::ResizeEast, P::ResizeNorth, P::ResizeNorthEast, P::ResizeNorthWest, P::ResizeSouth,
            P::ResizeSouthEast, P::ResizeSouthWest, P::ResizeWest, P::ResizeHorizontal, P::ResizeVertical,
            P::ResizeDiagonalUp, P::ResizeDiagonalDown, P::ResizeColumn, P::ResizeRow, P::AllScroll, P::ZoomIn, P::ZoomOut };
        static_assert(std::size(shapes) == std::size(css::cursor_keywords));
        return shapes[static_cast<std::size_t>(keyword)];
    }

    // A link under a window point: its URL, resolved against the document it
    // is in; the frame that document is shown in, when it is a frame's; and
    // its target attribute.
    struct LinkHit {
        net::Url url;
        dom::Element const* frame = nullptr;
        std::string target;
    };

    std::optional<LinkHit> link_under(int x, int y)
    {
        ChromeLayout const c = layout_chrome();
        Tab* const tab = active_tab();
        HistoryEntry const* const entry = tab ? tab->current() : nullptr;
        if (!tab || !tab->document || !entry || !c.content.contains(x, y))
            return std::nullopt;
        float px = static_cast<float>(x - c.content.x);
        float py = static_cast<float>(y - c.content.y + tab->scroll_y);
        std::vector<FrameStep> const chain = frames_at(*tab, px, py);
        layout::Fragment const* root = &tab->layout.root;
        net::Url base = base_of(*tab, *entry);
        css::StyleMap const* styles = &tab->styles;
        dom::Element const* link_frame = nullptr;
        if (!chain.empty()) {
            FrameStep const& step = chain.back();
            root = &step.view->layout.root;
            styles = &step.view->styles;
            base = step.view->realm->base_url();
            link_frame = step.container;
            px = step.x;
            py = step.y;
        }
        dom::Element const* const hit = target_at(*root, px, py, *styles);
        for (dom::Node const* node = hit; node; node = node->parent()) {
            if (!node->is_element())
                continue;
            auto const& element = static_cast<dom::Element const&>(*node);
            if (!element.is_html("a"))
                continue;
            dom::Attr const* const href = element.find_attribute("href");
            if (!href)
                continue;
            std::optional<net::Url> url = net::parse_url(href->value, &base);
            if (!url)
                return std::nullopt;
            dom::Attr const* const target = element.find_attribute("target");
            return LinkHit { std::move(*url), link_frame, target ? target->value : std::string() };
        }
        return std::nullopt;
    }

    std::optional<net::Url> link_at(int x, int y)
    {
        std::optional<LinkHit> const hit = link_under(x, y);
        return hit ? std::optional<net::Url>(hit->url) : std::nullopt;
    }

    struct TextHit {
        int x = 0;
        int y = 0;
    };

    // `skip` counts down the runs that hold the text and are passed over: the
    // nth of them is asked for with n - 1.
    std::optional<TextHit> find_text_in(layout::Fragment const& fragment, std::string const& needle,
        Tab const& tab, ChromeLayout const& c, std::size_t& skip) const
    {
        for (layout::TextRun const& run : fragment.runs) {
            std::string const text = to_utf8(run.text);
            std::size_t const at = text.find(needle);
            if (at == std::string::npos)
                continue;
            if (skip > 0) {
                --skip;
                continue;
            }
            std::size_t const before = decode_utf8(text.substr(0, at)).size();
            std::size_t const length = decode_utf8(needle).size();
            float const start = prefix_width(run, before);
            float const center_x = run.x + start + (prefix_width(run, before + length) - start) / 2.0f;
            float const center_y = run.baseline_y - run_metrics(run).ascent / 2.0f;
            return TextHit { c.content.x + static_cast<int>(center_x),
                c.content.y + static_cast<int>(center_y) - tab.scroll_y };
        }
        for (layout::Fragment const& child : fragment.children) {
            if (std::optional<TextHit> const hit = find_text_in(child, needle, tab, c, skip))
                return hit;
        }
        return std::nullopt;
    }

    void refresh_hover()
    {
        if (mouse_x >= 0 && mouse_y >= 0)
            update_hover(mouse_x, mouse_y);
    }

    void update_hover(int x, int y)
    {
        // What is under the pointer is asked of the page as it is laid out
        // for the window as it is now.
        if (Tab* const front = active_tab())
            ensure_fresh(*front);
        int const from_x = mouse_x;
        int const from_y = mouse_y;
        mouse_x = x;
        mouse_y = y;
        ChromeLayout const c = layout_chrome();
        Hover next = Hover::None;
        std::size_t index = 0;
        std::size_t level = 0;
        std::optional<net::Url> link;
        dom::Element const* link_frame = nullptr;
        std::string link_target;
        for (std::size_t i = 0; i < c.tabs.size(); ++i) {
            if (c.tab_close_buttons[i].contains(x, y)) {
                next = Hover::TabClose;
                index = i;
                break;
            }
            if (c.tabs[i].contains(x, y)) {
                next = Hover::Tab;
                index = i;
                break;
            }
        }
        if (next == Hover::None) {
            if (c.new_tab_button.contains(x, y))
                next = Hover::NewTab;
            else if (c.window_controls && c.close_button.contains(x, y))
                next = Hover::WindowClose;
            else if (c.window_controls && c.maximize_button.contains(x, y))
                next = Hover::Maximize;
            else if (c.window_controls && c.minimize_button.contains(x, y))
                next = Hover::Minimize;
            else if (c.window_controls && c.tab_strip.contains(x, y))
                next = Hover::DragHandle; // the strip's empty part moves the window
            else if (c.back_button.contains(x, y))
                next = Hover::Back;
            else if (c.forward_button.contains(x, y))
                next = Hover::Forward;
            else if (c.reload_button.contains(x, y))
                next = Hover::Reload;
            else if (c.reader_button.contains(x, y))
                next = Hover::Reader;
            else if (c.star_button.contains(x, y))
                next = Hover::Star;
            else if (!c.bookmarks_bar.is_empty() && c.bookmarks_bar.contains(x, y)) {
                next = Hover::BookmarksBar;
                if (c.bookmarks_overflow.contains(x, y))
                    next = Hover::BookmarksOverflow;
                for (std::size_t i = 0; i < c.bookmark_items.size(); ++i) {
                    if (c.bookmark_items[i].contains(x, y)) {
                        next = Hover::Bookmark;
                        index = i;
                    }
                }
            }
            else if (c.menu_button.contains(x, y))
                next = Hover::MenuButton;
            else if (c.address.contains(x, y))
                next = Hover::Address;
            else if (c.permission_allow.contains(x, y))
                next = Hover::PermissionAllow;
            else if (c.permission_block.contains(x, y))
                next = Hover::PermissionBlock;
            else if (c.permission_close.contains(x, y))
                next = Hover::PermissionClose;
            else if (c.permission_bar.contains(x, y))
                next = Hover::PermissionBar;
            else if (find_open && c.find_box.contains(x, y))
                next = Hover::FindBox;
            else if (devtools_open && c.devtools_tree.contains(x, y))
                next = Hover::DevtoolsTree;
            else if (devtools_open && c.devtools.contains(x, y))
                next = Hover::DevtoolsStyles;
            else if (c.content.contains(x, y)) {
                next = Hover::Content;
                // (In a shell that keeps the chrome alone, what is under the
                // pointer there is the page's engine's to know.)
                if (std::optional<LinkHit> found = pages_in_engines ? std::nullopt : link_under(x, y)) {
                    link = std::move(found->url);
                    link_frame = found->frame;
                    link_target = std::move(found->target);
                }
            }
        }
        if (palette_open) {
            // The palette lies over the content: what is under it is out of reach.
            for (std::size_t i = 0; i < c.palette_rows.size(); ++i) {
                if (c.palette_rows[i].contains(x, y)) {
                    next = Hover::PaletteRow;
                    index = i;
                    link.reset();
                    link_frame = nullptr;
                    break;
                }
            }
            if (next != Hover::PaletteRow && c.palette.contains(x, y)) {
                next = Hover::Palette;
                link.reset();
                link_frame = nullptr;
            }
        }
        if (Tab const* const front = active_tab(); pages_in_engines && front && front->page_menu_open && next != Hover::Content) {
            // A menu of the page's holds the pointer as one of the shell's does.
            next = Hover::None;
            index = 0;
        }
        if (!menus.empty()) {
            // An open menu holds the pointer: nothing under it or beside it
            // answers until it closes. The innermost menu is on top.
            next = Hover::None;
            index = 0;
            link.reset();
            link_frame = nullptr;
            link_target.clear();
            for (std::size_t l = std::min(c.menus.size(), menus.size()); l-- > 0 && next == Hover::None;) {
                MenuBox const& box = c.menus[l];
                for (std::size_t i = 0; i < box.rows.size(); ++i) {
                    if (!box.rows[i].contains(x, y))
                        continue;
                    if (menus[l].items[i].choosable()) {
                        next = Hover::MenuRow;
                        index = i;
                        level = l;
                    } else {
                        next = Hover::Menu;
                    }
                    break;
                }
                if (next == Hover::None && box.box.contains(x, y))
                    next = Hover::Menu;
            }
        }
        if (next != hover || index != hover_index || level != hover_level || !same_url(link, hover_link)
            || link_frame != hover_link_frame) {
            hover = next;
            hover_index = index;
            hover_level = level;
            hover_link = std::move(link);
            hover_link_frame = link_frame;
            hover_link_target = std::move(link_target);
            // What the page shows of the hover comes by its restyle.
            if (engine_self != nullptr)
                dirty.covered();
            else
                dirty.mark();
        }
        if (!menus.empty())
            follow_pointer_in_menus(from_x, from_y);
        tell_page_pointer(x, y);
        if (pages_in_engines) {
            // The page hears where the pointer is over it, at the point of
            // its own frame, and that it has left.
            if (hover == Hover::Content || (page_buttons & 2) != 0) {
                auto const [px, py] = to_page(x, y);
                pointer_on_page = true;
                if (Tab* const front = active_tab())
                    ask(*front, [px, py](Browser& shell) { shell.m_impl->update_hover(px, py); }, true);
            } else if (pointer_on_page) {
                pointer_on_page = false;
                ask_front([](Browser& shell) { shell.m_impl->update_hover(-1, -1); });
            }
        }
    }

    // A button that went down on the page is the page's: pressed at the
    // point of its own frame, and its coming up told to it (mouse_up).
    void press_page(int x, int y, int button, platform::Modifiers const& modifiers)
    {
        auto const [px, py] = to_page(x, y);
        page_buttons |= 1 << button;
        if (button == 3 && page_threads) {
            // The page's menu may offer to paste: what there is to paste
            // comes with the press.
            ask_front([px, py, button, modifiers, offered = platform::clipboard_offers_content()](Browser& shell) {
                shell.m_impl->clipboard_offered = offered;
                shell.mouse_down(px, py, button, modifiers);
            });
            return;
        }
        ask_front([px, py, button, modifiers](Browser& shell) { shell.mouse_down(px, py, button, modifiers); });
    }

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
    bool clipboard_has_something() const
    {
        if (engine_self && engine_self->threaded)
            return clipboard_offered;
        return platform::clipboard_offers_content();
    }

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
    void with_clipboard(std::function<void(std::optional<platform::ClipboardContent>)> then)
    {
        {
            std::lock_guard const lock(wake_sink->mutex);
            wake_sink->wake = wake_window;
        }
        std::shared_ptr<platform::ClipboardRead> read = platform::start_clipboard_read([sink = wake_sink] {
            std::lock_guard const lock(sink->mutex);
            if (sink->wake)
                sink->wake();
        });
        deferred.push_back({ std::move(read), std::move(then) });
        hear_clipboard();
    }
    // What waited on a read that has come, in order. True when any ran.
    bool hear_clipboard()
    {
        bool ran = false;
        while (!deferred.empty() && (!deferred.front().read || deferred.front().read->done())) {
            Deferred next = std::move(deferred.front());
            deferred.pop_front();
            next.then(next.read ? next.read->take() : std::nullopt);
            ran = true;
        }
        return ran;
    }
    void key_into_page(std::size_t tab, KeyEvent const& key)
    {
        with_clipboard([this, tab, key](std::optional<platform::ClipboardContent> clip) {
            if (tab >= tabs.size())
                return;
            ask(tabs[tab], [clip, key](Browser& page) {
                page.m_impl->clipboard_told = clip;
                page.m_impl->clipboard_fresh = true;
                page.key_down(key);
            });
        });
    }
    // A paste the page's engine asks for (its menu's Paste, its own Ctrl+V
    // when nothing was told): read here, handed to that page.
    void paste_into_page(std::size_t tab)
    {
        with_clipboard([this, tab](std::optional<platform::ClipboardContent> clip) {
            if (tab >= tabs.size())
                return;
            ask(tabs[tab], [clip](Browser& page) {
                page.m_impl->clipboard_told = clip;
                page.m_impl->clipboard_fresh = true;
                page.m_impl->paste();
            });
        });
    }
    std::optional<platform::ClipboardContent> read_clipboard_content() const
    {
        if (engine_self && engine_self->threaded)
            return clipboard_told;
        return platform::read_clipboard();
    }
    std::optional<std::string> read_clipboard() const
    {
        std::optional<platform::ClipboardContent> content = read_clipboard_content();
        if (!content)
            return std::nullopt;
        return std::move(content->text);
    }
    std::uint64_t clipboard_writes = 0;
    void write_clipboard_content(platform::ClipboardContent const& content)
    {
        ++clipboard_writes;
        if (engine_self && engine_self->threaded) {
            clipboard_told = content;
            ask_shell([content](Impl&, std::size_t) { platform::write_clipboard(content); });
            return;
        }
        platform::write_clipboard(content);
    }
    void write_clipboard(std::string const& text)
    {
        write_clipboard_content(platform::ClipboardContent { text, {}, {} });
    }

    // The page hears `copy`, `cut` or `paste` first (Clipboard API §5): a
    // listener that cancels it takes the action as its own, and what it
    // put in clipboardData is what the clipboard holds. True when the page
    // took it.
    bool page_took_clipboard(Tab& tab, std::string_view type, platform::ClipboardContent const* pasted = nullptr)
    {
        // The document the focus is in hears it: a frame's editor's own.
        std::optional<EditingFocus> const editing = editing_focus(tab);
        bindings::Realm* const realm = editing ? editing->realm : tab.realm.get();
        if (!realm)
            return false;
        script_started = std::chrono::steady_clock::now();
        bindings::Realm::ClipboardItems items;
        if (pasted)
            items = { pasted->text, pasted->html, pasted->png };
        bindings::Realm::ClipboardOutcome const outcome = realm->clipboard_event(type, pasted ? &items : nullptr);
        if (outcome.items)
            write_clipboard_content(platform::ClipboardContent { outcome.items->text, outcome.items->html, {} });
        if (outcome.cancelled) {
            ensure_fresh(tab);
            dirty.mark();
        }
        return outcome.cancelled;
    }

    // What the page's selection copies as: its text, and its markup.
    platform::ClipboardContent page_selection_content(Tab& tab)
    {
        platform::ClipboardContent content { selected_text(tab), {} };
        std::optional<EditingFocus> const editing = editing_focus(tab);
        bindings::Realm* const realm = editing ? editing->realm : tab.selection_frame ? nullptr : tab.realm.get();
        if (realm && !content.text.empty()) {
            push_selection(tab);
            content.html = realm->selection_markup();
        }
        return content;
    }

    // A key the page is to hear, and then its engine's own handling of it.
    void key_to_page(KeyEvent const& key)
    {
        // (The key that asks for the page's menu, or to paste, brings what
        // is on the clipboard with it.)
        bool const may_paste = key.key == Key::Menu || (key.key == Key::F10 && key.shift)
            || (key.ctrl && key.key == Key::Letter && key.letter == U'V');
        if (may_paste && page_threads) {
            if (key.key == Key::Letter) {
                // Ctrl+V: what is on the clipboard, read first, comes with it.
                with_clipboard([this, key](std::optional<platform::ClipboardContent> clip) {
                    ask_front_now([key, clip](Browser& shell) {
                        shell.m_impl->clipboard_told = clip;
                        shell.m_impl->clipboard_fresh = true;
                        shell.key_down(key);
                    });
                });
                return;
            }
            // A menu's key: whether there is anything to paste.
            ask_front([key, offered = platform::clipboard_offers_content()](Browser& shell) {
                shell.m_impl->clipboard_offered = offered;
                shell.key_down(key);
            });
            return;
        }
        ask_front([key](Browser& shell) { shell.key_down(key); });
    }

    // --- The command palette ----------------------------------------------------

    static std::string ascii_lowercase(std::string_view text)
    {
        std::string out(text);
        for (char& c : out)
            c = static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
        return out;
    }

    // Every command the shell has right now, in the order the palette
    // lists them: the tabs, the containers and the themes by name.
    std::vector<Command> palette_command_list()
    {
        std::vector<Command> commands;
        commands.push_back({ "New tab", [this] { new_tab(); } });
        for (Browser::Container const& container : containers)
            commands.push_back({ "New tab in " + container.name, [this, name = container.name] { new_tab_in(name); } });
        commands.push_back({ "Close tab", [this] { close_tab(active); } });
        if (!closed_tabs.empty())
            commands.push_back({ "Reopen closed tab", [this] { reopen_closed_tab(); } });
        commands.push_back({ "Duplicate tab", [this] { duplicate_tab(active); } });
        commands.push_back({ "Reload", [this] { reload(); } });
        commands.push_back({ "Back", [this] { go(-1); } });
        commands.push_back({ "Forward", [this] { go(+1); } });
        commands.push_back({ "Find in page", [this] { open_find(); } });
        commands.push_back({ "More themes\xe2\x80\xa6", [this] { open_themes_page(); } });
        commands.push_back({ page_bookmarked() ? "Remove this page's bookmark" : "Bookmark this page", [this] { bookmark_page(); } });
        commands.push_back({ "Show or hide the bookmarks bar", [this] { toggle_bookmarks_bar(); } });
        commands.push_back({ "Manage bookmarks", [this] { open_bookmarks_page(); } });
        commands.push_back({ "Reader mode", [this] { toggle_reader(); } });
        commands.push_back({ "Developer tools", [this] { toggle_devtools(); } });
        commands.push_back({ "View source", [this] { view_source(); } });
        for (std::size_t i = 0; i < tabs.size(); ++i)
            commands.push_back({ "Switch to tab: " + tab_title(tabs[i]), [this, i] { select_tab(i); } });
        for (Browser::ThemePreset const& preset : theme_presets)
            commands.push_back({ "Theme: " + preset.name, [this, path = preset.path] { put_on_theme(path); } });
        return commands;
    }

    // The commands whose labels carry every word of the query, in order.
    void filter_palette()
    {
        std::vector<std::string> words;
        std::string const query = ascii_lowercase(palette_query);
        std::size_t start = 0;
        while (start < query.size()) {
            while (start < query.size() && query[start] == ' ')
                ++start;
            std::size_t end = start;
            while (end < query.size() && query[end] != ' ')
                ++end;
            if (end > start)
                words.push_back(query.substr(start, end - start));
            start = end;
        }
        palette_matches.clear();
        for (std::size_t i = 0; i < palette_commands.size(); ++i) {
            std::string const label = ascii_lowercase(palette_commands[i].label);
            bool all = true;
            for (std::string const& word : words)
                all = all && label.find(word) != std::string::npos;
            if (all)
                palette_matches.push_back(i);
        }
        palette_index = 0;
        dirty.mark();
    }

    void open_palette(std::string const& query)
    {
        blur_address();
        blur_find();
        hints_active = false;
        palette_open = true;
        palette_query = query;
        palette_caret = query.size();
        palette_select_all = false;
        palette_commands = palette_command_list();
        filter_palette();
        refresh_hover();
    }

    void close_palette()
    {
        if (!palette_open)
            return;
        palette_open = false;
        palette_query.clear();
        palette_caret = 0;
        palette_select_all = false;
        palette_commands.clear();
        palette_matches.clear();
        palette_index = 0;
        refresh_hover();
        dirty.mark();
    }

    // The first of the matches shown: the list scrolls to keep the
    // highlighted one among the rows.
    std::size_t palette_first_shown() const
    {
        return palette_index >= palette_rows_shown ? palette_index - palette_rows_shown + 1 : 0;
    }

    std::string palette_selection() const
    {
        if (!palette_open || palette_index >= palette_matches.size())
            return {};
        return palette_commands[palette_matches[palette_index]].label;
    }

    // Runs the match at `which` among the matches: the palette closes
    // first, since the command may open something of its own.
    void run_palette_match(std::size_t which)
    {
        if (which >= palette_matches.size()) {
            close_palette();
            return;
        }
        std::function<void()> const run = palette_commands[palette_matches[which]].run;
        close_palette();
        if (run)
            run();
        dirty.mark();
    }

    void edit_palette(KeyEvent const& key)
    {
        if (key.key == Key::Enter) {
            run_palette_match(palette_index);
            return;
        }
        if (key.key == Key::Escape) {
            close_palette();
            return;
        }
        if (key.key == Key::Down || key.key == Key::Up) {
            if (!palette_matches.empty()) {
                std::size_t const count = palette_matches.size();
                palette_index = key.key == Key::Down ? (palette_index + 1) % count : (palette_index + count - 1) % count;
                dirty.mark();
            }
            return;
        }
        if (edit_text(palette_query, palette_caret, palette_select_all, key))
            filter_palette();
    }

    void type_into_palette(char32_t code_point)
    {
        if (palette_select_all) {
            palette_query.clear();
            palette_caret = 0;
            palette_select_all = false;
        }
        std::string utf8;
        append_utf8(utf8, code_point);
        palette_query.insert(palette_caret, utf8);
        palette_caret += utf8.size();
        filter_palette();
    }

    // A theme preset chosen: put on now, and left for the host to keep.
    void put_on_theme(std::string const& path)
    {
        std::vector<std::string> problems;
        std::optional<Theme> loaded = Theme::load(path, &problems);
        if (!loaded)
            return;
        set_base_theme(std::move(*loaded));
        theme_request = path;
        // A page put it on — its own page of themes, a theme it downloaded:
        // the theme is the window's, and the shell that keeps the chrome
        // puts it on there and on every other page.
        if (engine_self)
            ask_shell([path](Impl& shell, std::size_t tab) { shell.put_on_theme_from(path, tab); });
    }

    // The same, asked by the page of one of the shell's tabs, which has put
    // the theme on already.
    void put_on_theme_from(std::string const& path, std::size_t from)
    {
        std::shared_ptr<Engine> const asker = from < tabs.size() ? tabs[from].engine : nullptr;
        theme_told_by = asker.get();
        put_on_theme(path);
        theme_told_by = nullptr;
    }

    void set_base_theme(Theme loaded)
    {
        base_theme = std::move(loaded);
        theme = base_theme.scaled(scale);
        load_theme_pictures();
        if (pages_in_engines) {
            // Each page takes the theme itself, for what of it a page shows.
            for (std::size_t i = 0; i < tabs.size(); ++i) {
                if (tabs[i].engine && tabs[i].engine.get() != theme_told_by)
                    ask(tabs[i], [told = base_theme](Browser& shell) { shell.set_theme(told); });
            }
            refresh_hover();
            dirty.mark();
            return;
        }
        for (Tab& tab : tabs) {
            // The new-tab page is made of the theme's colors and pictures:
            // one that is showing is made again, not left in the theme it
            // opened under.
            HistoryEntry const* const entry = tab.current();
            if (entry && is_about_newtab(entry->url))
                render(tab);
            else
                relayout(tab);
        }
        refresh_hover();
        dirty.mark();
    }

    // The pictures the theme names, read and decoded, a surface at a time.
    // One that cannot be had — no such file, too large, in no format
    // decoded here — is left out, the rest of the theme stands, and
    // theme_problems says which and why.
    void load_theme_pictures()
    {
        // (An engine draws no header: the theme's pictures, and the face the
        // chrome's words are set in, are the shell's that keeps the chrome.)
        if (engine_self)
            return;
        // The face its words are set in goes on with the rest of the theme.
        set_chrome_font_family(base_theme.font_family);
        bookmark_widths_at = ~std::uint64_t { 0 }; // another face, other widths
        theme_problems.clear();
        auto const load = [&](std::vector<ThemePicture> const& named, ThemeLayers& into, char const* surface) {
            into = ThemeLayers {};
            for (std::size_t i = 0; i < named.size(); ++i) {
                auto const problem = [&](std::string const& what) {
                    theme_problems.push_back(std::string("theme: images.") + surface + "[" + std::to_string(i)
                        + "]: " + what + ": " + named[i].path);
                };
                std::error_code error;
                std::uintmax_t const size = std::filesystem::file_size(named[i].path, error);
                if (error) {
                    problem("cannot read");
                    continue;
                }
                if (size > max_theme_picture_bytes) {
                    problem("larger than a theme's picture may be");
                    continue;
                }
                std::vector<std::uint8_t> bytes;
                bool opened = false;
                {
                    std::ifstream file(named[i].path, std::ios::binary);
                    opened = static_cast<bool>(file);
                    if (opened)
                        bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
                }
                if (!opened) {
                    problem("cannot read"); // there, and not ours to open
                    continue;
                }
                std::optional<Bitmap> decoded = decode_image_bytes(bytes);
                if (!decoded || decoded->width() <= 0 || decoded->height() <= 0) {
                    problem("not a picture in a format read here");
                    continue;
                }
                if (static_cast<std::int64_t>(decoded->width()) * decoded->height() > max_theme_picture_pixels) {
                    problem("more pixels than a theme's picture may have");
                    continue;
                }
                ThemeLayers::Layer layer { std::move(*decoded), named[i], std::nullopt, 0, nullptr, -1 };
                if (std::optional<AnimatedImage> moving = AnimatedImage::open(std::move(bytes))) {
                    layer.animation = std::make_unique<AnimatedImage>(std::move(*moving));
                    layer.picture = layer.animation->canvas();
                }
                into.layers.push_back(std::move(layer));
            }
        };
        load(base_theme.frame_pictures, frame_pictures, "frame");
        load(base_theme.toolbar_pictures, toolbar_pictures, "toolbar");
        load(base_theme.tab_background_pictures, tab_background_pictures, "tab-background");
    }

    // A theme's pictures that move take the frames that have come due. Only
    // the header is to be painted again for it — the page under it has not
    // changed, and painting a page ten times a second for a tab strip's
    // sake is what makes a moving theme cost something. A window that slept
    // (a stall, a suspended machine) does not play back what it missed.
    bool advance_theme_pictures()
    {
        if (!window_visible)
            return false; // nobody is looking
        double const now = script_now();
        bool moved = false;
        for (ThemeLayers* const surface : { &frame_pictures, &toolbar_pictures, &tab_background_pictures }) {
            for (ThemeLayers::Layer& layer : surface->layers) {
                if (!layer.animation || layer.animation->finished())
                    continue;
                if (layer.next_frame_at < 0)
                    layer.next_frame_at = now + layer.animation->delay_ms();
                if (now < layer.next_frame_at)
                    continue;
                int steps = 0;
                while (now >= layer.next_frame_at && steps < 8 && layer.animation->advance()) {
                    layer.next_frame_at += layer.animation->delay_ms();
                    ++steps;
                }
                if (now >= layer.next_frame_at)
                    layer.next_frame_at = now + layer.animation->delay_ms();
                if (steps == 0)
                    continue;
                layer.picture = layer.animation->canvas();
                layer.scaled.reset();
                layer.scaled_for = 0;
                surface->laid.reset();
                moved = true;
            }
        }
        if (moved)
            header_dirty = true;
        return moved;
    }

    // Milliseconds until a theme's picture is next due a frame; nullopt when
    // none moves.
    // --- The caret's blink ------------------------------------------------------------

    // A key or a button: the caret shows, steady, from now.
    void caret_rests()
    {
        caret_rest_from = script_now();
        if (!caret_drawn_shown)
            dirty.mark();
    }

    // A caret is being drawn by this Browser: the address bar's, the find
    // bar's or the palette's, or a page's field or editor that has the focus.
    bool caret_displayed()
    {
        if (address_focus || find_focus || palette_open)
            return true;
        if (page_threads || pages_in_engines)
            return false; // the pages' engines blink their own
        Tab* const tab = active_tab();
        return tab && (tab_with_focused_control() == tab || editing_focus(*tab).has_value());
    }

    // The phase now: shown while blinking is off, while the window is not
    // the one in front (a caret is not drawn at all then — see caret_shown),
    // and once the blink has rested.
    bool caret_phase_shown() const
    {
        if (!caret_blinks)
            return true;
        std::optional<platform::CaretBlink> const blink = caret_blink_now();
        if (!blink || blink->half_ms <= 0)
            return true;
        auto const elapsed = static_cast<long long>(std::max(0.0, script_now() - caret_rest_from.value_or(script_now())));
        if (blink->timeout_ms > 0 && elapsed >= blink->timeout_ms)
            return true;
        return (elapsed / blink->half_ms) % 2 == 0;
    }

    // Whether a caret is drawn in this picture: not in a window behind
    // another (as in every browser), else as the blink has it.
    bool caret_shown()
    {
        bool const shown = caret_phase_shown();
        caret_drawn_shown = shown;
        return window_active && shown;
    }

    std::optional<double> next_caret_flip_ms()
    {
        if (!caret_blinks || !window_visible || !window_active || !caret_displayed())
            return std::nullopt;
        std::optional<platform::CaretBlink> const blink = caret_blink_now();
        if (!blink || blink->half_ms <= 0)
            return std::nullopt;
        auto const elapsed = static_cast<long long>(std::max(0.0, script_now() - caret_rest_from.value_or(script_now())));
        if (blink->timeout_ms > 0 && elapsed >= blink->timeout_ms)
            return caret_drawn_shown ? std::nullopt : std::optional<double>(0.0);
        return static_cast<double>(blink->half_ms - elapsed % blink->half_ms) + 1.0;
    }

    // The loop woke: a caret whose phase has turned is drawn again.
    bool advance_caret()
    {
        if (!caret_blinks || !caret_displayed())
            return false;
        if (caret_phase_shown() == caret_drawn_shown)
            return false;
        dirty.mark();
        return true;
    }

    // The time the planes of the page in front are shown at (ScrollPicture::
    // planes): the page's own frame while the page keeps up, so that they
    // stand where the page itself would paint them; the clock's once the
    // page has fallen two frames behind — its thread is kept — so that they
    // go on moving. None when the page in front has none that still move.
    std::optional<double> planes_time() const
    {
        if (!shown_scroll || shown_scroll->planes.empty() || !shown_scroll->in_parts || !window_visible)
            return std::nullopt;
        double const now = script_now();
        return now - shown_scroll->frame_ms > 34 ? now : shown_scroll->frame_ms;
    }
    bool planes_move(double at_ms) const
    {
        if (!shown_scroll)
            return false;
        for (ShownPlane const& shown : shown_scroll->planes) {
            if (!shown.motion || shown.motion->to_page.empty())
                continue;
            if (shown.motion->repeats
                || at_ms < shown.motion->first_ms + shown.motion->step_ms * static_cast<double>(shown.motion->to_page.size() - 1))
                return true;
        }
        return false;
    }
    // The planes' next frame, when the time they are shown at has moved.
    bool advance_planes()
    {
        std::optional<double> const at = planes_time();
        if (!at || (planes_shown_at && *planes_shown_at == *at) || !planes_move(*at))
            return false;
        content_dirty = true;
        return true;
    }

    bool advance_clockwork()
    {
        bool const theme_ran = advance_theme_pictures();
        bool const caret_ran = advance_caret();
        bool const glided = advance_glide();
        bool const planes_ran = advance_planes();
        return theme_ran || caret_ran || glided || planes_ran;
    }

    std::optional<double> next_clockwork_ms()
    {
        std::optional<double> due = next_theme_frame_ms();
        if (smooth.running)
            due = due ? std::min(*due, 8.0) : 8.0; // the glide's frames
        if (std::optional<double> const at = planes_time(); at && planes_move(*at))
            due = due ? std::min(*due, 8.0) : 8.0; // the planes', while the page may be kept
        if (std::optional<double> const flip = next_caret_flip_ms(); flip && (!due || *flip < *due))
            due = flip;
        return due;
    }

    std::optional<double> next_theme_frame_ms() const
    {
        if (!window_visible)
            return std::nullopt; // and the loop is not woken for it
        std::optional<double> soonest;
        for (ThemeLayers const* const surface : { &frame_pictures, &toolbar_pictures, &tab_background_pictures }) {
            for (ThemeLayers::Layer const& layer : surface->layers) {
                if (!layer.animation || layer.animation->finished())
                    continue;
                double const due = layer.next_frame_at < 0 ? script_now() + layer.animation->delay_ms()
                                                           : layer.next_frame_at;
                if (!soonest || due < *soonest)
                    soonest = due;
            }
        }
        if (!soonest)
            return std::nullopt;
        return std::max(0.0, *soonest - script_now());
    }

    // A surface's pictures as they lie over `area` — the header, from the
    // window's top left — at this scale, back to front: each held where
    // its theme holds it and repeated from there as it says. Laid out when
    // first asked for and again when the area or the scale has changed;
    // null for a surface with no pictures.
    Bitmap const* laid_pictures(ThemeLayers& surface, Rect const& area)
    {
        if (surface.layers.empty() || area.is_empty())
            return nullptr;
        if (surface.laid && surface.laid->width() == area.width && surface.laid->height() == area.height
            && surface.laid_scale == scale)
            return &*surface.laid;
        Bitmap laid(area.width, area.height, Color::rgba(0, 0, 0, 0));
        auto const floor_div = [](int value, int by) { return value >= 0 ? value / by : -((-value + by - 1) / by); };
        for (auto layer = surface.layers.rbegin(); layer != surface.layers.rend(); ++layer) {
            // A picture's size is in CSS px, as every metric of a theme is.
            int const tile_width = std::max(1, static_cast<int>(std::lround(static_cast<float>(layer->picture.width()) * scale)));
            int const tile_height = std::max(1, static_cast<int>(std::lround(static_cast<float>(layer->picture.height()) * scale)));
            auto const held = [&](ThemePicture::Hold hold, int room, int size) {
                switch (hold) {
                case ThemePicture::Hold::Start: return 0;
                case ThemePicture::Hold::Center: return floor_div(room - size, 2);
                case ThemePicture::Hold::End: return room - size;
                }
                return 0;
            };
            // Where the picture itself lies.
            int const at_x = held(layer->how.across, area.width, tile_width);
            int const at_y = held(layer->how.down, area.height, tile_height);
            bool const repeats = layer->how.repeat_across || layer->how.repeat_down;
            if (!repeats || static_cast<std::int64_t>(tile_width) * tile_height > max_theme_tile_pixels) {
                // Shown once, or so large that few copies fit: drawn
                // straight in, copy by copy. Only what lands inside the
                // area is worked out, so a wallpaper held by its top costs
                // the strip of it that shows, at any scale.
                int const first_x = layer->how.repeat_across ? at_x + floor_div(-at_x, tile_width) * tile_width : at_x;
                int const first_y = layer->how.repeat_down ? at_y + floor_div(-at_y, tile_height) * tile_height : at_y;
                for (int y = first_y; y < area.height; y += tile_height) {
                    for (int x = first_x; x < area.width; x += tile_width) {
                        laid.draw_scaled(layer->picture, Rect { x, y, tile_width, tile_height });
                        if (!layer->how.repeat_across)
                            break;
                    }
                    if (!layer->how.repeat_down)
                        break;
                }
                continue;
            }
            // A tile: scaled once and kept, then read around and around,
            // so that a tile of a pixel or two costs the area and not a
            // call for every copy.
            Bitmap const* tile = &layer->picture;
            if (scale != 1) {
                if (!layer->scaled || layer->scaled_for != scale) {
                    Bitmap scaled(tile_width, tile_height, Color::rgba(0, 0, 0, 0));
                    scaled.draw_scaled(layer->picture, Rect { 0, 0, tile_width, tile_height });
                    layer->scaled = std::move(scaled);
                    layer->scaled_for = scale;
                }
                tile = &*layer->scaled;
            }
            int const from_x = layer->how.repeat_across ? 0 : std::max(0, at_x);
            int const to_x = layer->how.repeat_across ? area.width : std::min(area.width, at_x + tile_width);
            int const from_y = layer->how.repeat_down ? 0 : std::max(0, at_y);
            int const to_y = layer->how.repeat_down ? area.height : std::min(area.height, at_y + tile_height);
            for (int y = from_y; y < to_y; ++y) {
                int const tile_y = (y - at_y) - floor_div(y - at_y, tile_height) * tile_height;
                for (int x = from_x; x < to_x; ++x) {
                    int const tile_x = (x - at_x) - floor_div(x - at_x, tile_width) * tile_width;
                    laid.blend_pixel(x, y, tile->pixel(tile_x, tile_y));
                }
            }
        }
        surface.laid = std::move(laid);
        surface.laid_scale = scale;
        return &*surface.laid;
    }

    // A surface's pictures shown through `clip` — and, for a tab, through
    // the rows of its rounded shape, so that they land on the pixels the
    // tab's own fill takes and on no other.
    void paint_pictures(ThemeLayers& surface, Rect const& area, std::vector<Rect> const& through)
    {
        Bitmap const* const laid = laid_pictures(surface, area);
        if (!laid)
            return;
        for (Rect const& clip : through) {
            if (clip.is_empty())
                continue;
            frame.set_clip(clip);
            frame.draw(*laid, area.x, area.y);
        }
        frame.set_clip(std::nullopt);
    }

    // --- Menus ---------------------------------------------------------------------

    int menu_row_height() const { return static_cast<int>(theme.font_size * 2); }
    int menu_separator_height() const { return theme.padding + theme.border_width; }
    // The room between a menu's edge and its rows: a menu opens with its
    // corner at the pointer, and the pointer must not be on an item then.
    int menu_inset() const { return std::max(3, theme.padding / 2 + theme.border_width); }

    // An open menu's box and its rows. The outermost hangs from its corner
    // — its far corner, when it is aligned to its right — and goes to the
    // pointer's other side where the window leaves it no room; a submenu
    // hangs beside the row that opened it, on whichever side has room. A
    // window too short for every row shows the rows it has room for.
    MenuBox lay_out_menu(MenuLevel const& level, MenuBox const* parent) const
    {
        Theme const& t = theme;
        // The widest label and the widest shortcut as the chrome's face
        // measures them, and between and beside them room counted in the
        // width of its figures.
        float const figure = text_width(U"0", t.font_size);
        float label_width = 0;
        float shortcut_width = 0;
        bool any_checked = false;
        bool any_children = false;
        int rows_height = 0;
        for (MenuItem const& item : level.items) {
            label_width = std::max(label_width, text_width(decode_utf8(item.label), t.font_size));
            shortcut_width = std::max(shortcut_width, text_width(decode_utf8(item.shortcut), t.font_size));
            any_checked = any_checked || item.checked;
            any_children = any_children || !item.children.empty();
            rows_height += item.separator() ? menu_separator_height() : menu_row_height();
        }
        // The label, a column for the check marks when any item has one, and
        // at the right end the shortcuts or the mark of a submenu.
        float const right_column = std::max(shortcut_width > 0 ? shortcut_width + 3 * figure : 0.0f,
            any_children ? 2 * figure : 0.0f);
        float const columns = label_width + (any_checked ? 2 * figure : 0.0f) + right_column;
        int const inset = menu_inset();
        int const wanted = static_cast<int>(std::ceil(columns)) + 4 * t.padding + 2 * inset;
        int const least = static_cast<int>(std::ceil(12 * figure)) + 4 * t.padding + 2 * inset;
        int const box_width = std::min(std::max(wanted, least), std::max(1, width));
        int const box_height = std::min(rows_height + 2 * inset, std::max(1, height));
        int x = level.x;
        int y = level.y;
        if (parent && level.parent_row && *level.parent_row < parent->rows.size()) {
            // To the parent's right; to its left when only that side has
            // room; and with room on neither, against the window's edge on
            // the roomier side, over as little of the parent as it can be.
            int const overlap = 2 * t.border_width;
            int const to_right = parent->box.right() - overlap;
            int const to_left = parent->box.x - box_width + overlap;
            if (to_right + box_width <= width)
                x = to_right;
            else if (to_left >= 0)
                x = to_left;
            else
                x = width - parent->box.right() >= parent->box.x ? width - box_width : 0;
            y = parent->rows[*level.parent_row].y - inset;
        } else {
            if (level.right_aligned)
                x -= box_width;
            else if (x + box_width > width)
                x = level.x - box_width;
            if (y + box_height > height)
                y = level.y - box_height >= 0 ? level.y - box_height : height - box_height;
        }
        x = std::clamp(x, 0, std::max(0, width - box_width));
        y = std::clamp(y, 0, std::max(0, height - box_height));
        MenuBox box;
        box.box = Rect { x, y, box_width, box_height };
        int row_y = y + inset;
        for (MenuItem const& item : level.items) {
            int const row_height = item.separator() ? menu_separator_height() : menu_row_height();
            if (row_y + row_height > box.box.bottom() - inset)
                break;
            box.rows.push_back(Rect { x + inset, row_y, box_width - 2 * inset, row_height });
            row_y += row_height;
        }
        return box;
    }

    // A separator divides two groups of items: one at either end, or a
    // second in a row, divides nothing and is dropped.
    static void tidy_menu(std::vector<MenuItem>& items)
    {
        std::vector<MenuItem> kept;
        for (MenuItem& item : items) {
            if (item.separator() && (kept.empty() || kept.back().separator()))
                continue;
            tidy_menu(item.children);
            kept.push_back(std::move(item));
        }
        while (!kept.empty() && kept.back().separator())
            kept.pop_back();
        items = std::move(kept);
    }

    void open_menu(std::vector<MenuItem> items, int x, int y, bool right_aligned = false)
    {
        close_menus();
        tidy_menu(items);
        if (items.empty())
            return;
        MenuLevel level;
        level.items = std::move(items);
        level.x = x;
        level.y = y;
        level.right_aligned = right_aligned;
        menus.push_back(std::move(level));
        refresh_hover();
        dirty.mark();
    }

    void close_menus()
    {
        if (menus.empty())
            return;
        menus.clear();
        main_menu_open = false;
        refresh_hover();
        dirty.mark();
    }

    // The next item that can be chosen after `from` — before it, going
    // backwards — round the ends; from nowhere, the first or the last.
    static std::optional<std::size_t> next_choosable(std::vector<MenuItem> const& items,
        std::optional<std::size_t> from, bool forwards)
    {
        std::size_t const count = items.size();
        if (count == 0)
            return std::nullopt;
        std::size_t index = from ? *from : (forwards ? count - 1 : 0);
        for (std::size_t step = 0; step < count; ++step) {
            index = forwards ? (index + 1) % count : (index + count - 1) % count;
            if (items[index].choosable())
                return index;
        }
        return std::nullopt;
    }

    // The submenu of an item, open beside it; whatever was open deeper
    // than the item's own menu closes first.
    void open_submenu(std::size_t level, std::size_t index, bool highlight_first)
    {
        if (level >= menus.size() || index >= menus[level].items.size())
            return;
        menus.resize(level + 1);
        MenuLevel next;
        next.items = menus[level].items[index].children;
        next.parent_row = index;
        if (highlight_first)
            next.highlighted = next_choosable(next.items, std::nullopt, true);
        menus[level].highlighted = index;
        menus.push_back(std::move(next));
        dirty.mark();
    }

    // An item chosen: its submenu opens, or the menus close and it runs —
    // in that order, since what it does may open a menu of its own.
    void choose_menu_item_at(std::size_t level, std::size_t index, bool by_keyboard)
    {
        if (level >= menus.size() || index >= menus[level].items.size())
            return;
        MenuItem& item = menus[level].items[index];
        if (!item.choosable())
            return;
        if (!item.children.empty()) {
            open_submenu(level, index, by_keyboard);
            return;
        }
        std::function<void()> const run = std::move(item.run);
        close_menus();
        if (run)
            run();
        refresh_hover();
        dirty.mark();
    }

    bool choose_menu_item(std::string const& label)
    {
        for (std::size_t level = menus.size(); level-- > 0;) {
            std::vector<MenuItem> const& items = menus[level].items;
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (items[i].label == label && items[i].choosable()) {
                    choose_menu_item_at(level, i, false);
                    return true;
                }
            }
        }
        return false;
    }

    std::string menu_text() const
    {
        std::string out;
        if (menus.empty())
            return out;
        for (MenuItem const& item : menus.back().items) {
            if (!out.empty())
                out += " | ";
            if (item.separator()) {
                out += "-";
                continue;
            }
            std::string const label = (item.checked ? "*" : "") + item.label + (item.children.empty() ? "" : " >");
            out += item.enabled ? label : "(" + label + ")";
        }
        return out;
    }

    // The pointer highlights the item it is over and opens that item's
    // submenu, closing any other — unless it is on its way to the submenu
    // already open and only crossing the rows between: a move that goes
    // mostly towards that submenu leaves things as they are.
    void follow_pointer_in_menus(int from_x, int from_y)
    {
        if (hover != Hover::MenuRow || hover_level >= menus.size())
            return;
        std::size_t const level = hover_level;
        std::size_t const index = hover_index;
        bool const submenu_open = menus.size() > level + 1;
        if (menus[level].highlighted == index && (submenu_open || menus[level].items[index].children.empty()))
            return;
        if (submenu_open && from_x >= 0) {
            ChromeLayout const c = layout_chrome();
            if (level + 1 < c.menus.size()) {
                int const dx = mouse_x - from_x;
                int const dy = std::abs(mouse_y - from_y);
                bool const towards = c.menus[level + 1].box.x >= c.menus[level].box.x ? dx > 0 : dx < 0;
                if (towards && dy <= 2 * std::abs(dx))
                    return;
            }
        }
        menus.resize(level + 1);
        menus[level].highlighted = index;
        if (!menus[level].items[index].children.empty())
            open_submenu(level, index, false);
        dirty.mark();
    }

    // A key while a menu is open: every one of them is the menu's.
    void menu_key(KeyEvent const& key)
    {
        std::size_t const last = menus.size() - 1;
        std::optional<std::size_t> const highlighted = menus[last].highlighted;
        switch (key.key) {
        case Key::Escape:
            if (last > 0)
                menus.pop_back();
            else
                close_menus();
            break;
        case Key::Menu:
        case Key::F10:
            close_menus();
            break;
        case Key::Down: menus[last].highlighted = next_choosable(menus[last].items, highlighted, true); break;
        case Key::Up: menus[last].highlighted = next_choosable(menus[last].items, highlighted, false); break;
        case Key::Home: menus[last].highlighted = next_choosable(menus[last].items, std::nullopt, true); break;
        case Key::End: menus[last].highlighted = next_choosable(menus[last].items, std::nullopt, false); break;
        case Key::Right:
            if (highlighted && menus[last].items[*highlighted].choosable()
                && !menus[last].items[*highlighted].children.empty())
                open_submenu(last, *highlighted, true);
            break;
        case Key::Left:
            if (last > 0)
                menus.pop_back();
            break;
        case Key::Enter: // not Space: its text would arrive after the menu closed, at whatever has the focus
            if (highlighted)
                choose_menu_item_at(last, *highlighted, true);
            break;
        default:
            break;
        }
        dirty.mark();
    }

    // A letter typed at a menu goes to the next item that begins with it.
    void menu_letter(char32_t code_point)
    {
        MenuLevel& level = menus.back();
        std::size_t const count = level.items.size();
        if (count == 0 || code_point >= 0x80)
            return;
        auto const lower = [](char32_t c) {
            return static_cast<char32_t>(to_ascii_lowercase(static_cast<unsigned char>(c)));
        };
        std::size_t index = level.highlighted.value_or(count - 1);
        for (std::size_t step = 0; step < count; ++step) {
            index = (index + 1) % count;
            MenuItem const& item = level.items[index];
            if (!item.choosable() || static_cast<unsigned char>(item.label[0]) >= 0x80)
                continue;
            if (lower(static_cast<unsigned char>(item.label[0])) == lower(code_point)) {
                level.highlighted = index;
                dirty.mark();
                return;
            }
        }
    }

    // The items every menu builds from.
    static MenuItem menu_item(std::string label, std::string shortcut, std::function<void()> run, bool enabled = true)
    {
        MenuItem item;
        item.label = std::move(label);
        item.shortcut = std::move(shortcut);
        item.run = std::move(run);
        item.enabled = enabled;
        return item;
    }

    bool can_view_source() const
    {
        Tab const* const tab = active_tab();
        HistoryEntry const* const entry = tab ? tab->current() : nullptr;
        return entry && !entry->internal;
    }

    void view_source()
    {
        Tab const* const tab = active_tab();
        HistoryEntry const* const entry = tab ? tab->current() : nullptr;
        if (!entry || entry->internal)
            return;
        if (std::optional<net::Url> const url = net::parse_url("view-source:" + entry->final_url.serialize()))
            queue(active, *url, Mode::Push);
    }

    // A tab in each container, the default first: what "new container
    // tab" and "open link in new container tab" open into.
    std::vector<MenuItem> container_items(std::function<void(std::string const&)> const& open_in) const
    {
        std::vector<MenuItem> items;
        items.push_back(menu_item("No container", {}, [open_in] { open_in({}); }));
        for (Browser::Container const& container : containers)
            items.push_back(menu_item(container.name, {}, [open_in, name = container.name] { open_in(name); }));
        return items;
    }

    // The picture box under a page point.
    static dom::Element const* hit_picture(layout::Fragment const& fragment, float x, float y)
    {
        if (!reachable_within(fragment, x, y))
            return nullptr;
        for (layout::Fragment const& child : fragment.children) {
            if (dom::Element const* const hit = hit_picture(child, x, y))
                return hit;
        }
        if (fragment.image && fragment.element && x >= fragment.x && x < fragment.x + fragment.width
            && y >= fragment.y && y < fragment.y + fragment.height)
            return fragment.element;
        return nullptr;
    }

    // The picture under a window point — an <img>'s, in the page or in a
    // frame — by the URL the page chose for it.
    std::optional<net::Url> picture_under(int x, int y)
    {
        Tab* const tab = active_tab();
        HistoryEntry const* const entry = tab ? tab->current() : nullptr;
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        if (!tab || !entry || !point)
            return std::nullopt;
        std::vector<FrameStep> const chain = frames_at(*tab, point->first, point->second);
        layout::Fragment const* root = &tab->layout.root;
        net::Url base = base_of(*tab, *entry);
        float px = point->first;
        float py = point->second;
        if (!chain.empty()) {
            root = &chain.back().view->layout.root;
            base = chain.back().view->realm->base_url();
            px = chain.back().x;
            py = chain.back().y;
        }
        dom::Element const* const hit = hit_picture(*root, px, py);
        if (!hit || !hit->is_html("img"))
            return std::nullopt;
        std::optional<ImageSource> const source = select_image_source(*hit, &base, tab->style_media);
        return source ? std::optional<net::Url>(source->url) : std::nullopt;
    }

    // The extension a picture's bytes ask for, by what they begin with;
    // none when they are no format known here.
    static std::string picture_extension(std::vector<std::uint8_t> const& bytes)
    {
        auto const begins = [&](std::string_view prefix) {
            return bytes.size() >= prefix.size()
                && std::equal(prefix.begin(), prefix.end(), bytes.begin(),
                    [](char a, std::uint8_t b) { return static_cast<std::uint8_t>(a) == b; });
        };
        if (begins("\x89PNG"))
            return ".png";
        if (begins("GIF8"))
            return ".gif";
        if (begins("\xFF\xD8"))
            return ".jpg";
        if (begins("BM"))
            return ".bmp";
        if (begins("<svg") || begins("<?xml"))
            return ".svg";
        return {};
    }

    // A picture saved to the downloads folder, as a download is: fetched
    // as the page fetched it, which the cache answers.
    void save_picture(net::Url const& url)
    {
        Tab* const tab = active_tab();
        if (!tab || downloads_directory.empty())
            return;
        HistoryEntry const* const entry = tab->current();
        std::optional<std::vector<std::uint8_t>> const bytes = image_fetcher(*tab)(url);
        if (!bytes) {
            tab->status = "Could not fetch " + url.serialize();
        } else {
            std::string const referrer = entry ? referrer_for(&entry->final_url, url) : std::string();
            // A name without an extension — a data: URL's, a script's
            // endpoint — takes the one its bytes say it should have.
            std::string name = download_file_name(nullptr, url);
            if (name.find('.') == std::string::npos)
                name += picture_extension(*bytes);
            DownloadResult const saved = save_download(downloads_directory, name, *bytes, url, referrer);
            tab->status = saved.error.empty() ? "Saved " + saved.file_name + " to " + downloads_directory
                                              : "Could not save the picture: " + saved.error;
        }
        dirty.mark();
    }

    // The page hears a right click at a window point — `mousedown`, then
    // `contextmenu`, in the document the point is in — and answers whether
    // the shell's menu may show: preventing the default keeps it away.
    bool page_allows_menu(Tab& tab, int x, int y)
    {
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        if (!point || !tab.document)
            return true;
        std::vector<FrameStep> const chain = frames_at(tab, point->first, point->second);
        FrameView* const view = chain.empty() ? nullptr : chain.back().view;
        bindings::Realm* const realm = view ? view->realm : tab.realm.get();
        if (!realm)
            return true;
        layout::Fragment const& root = view ? view->layout.root : tab.layout.root;
        float const px = view ? chain.back().x : point->first;
        float const py = view ? chain.back().y : point->second;
        dom::Element const* const target = target_at(root, px, py, view ? view->styles : tab.styles);
        if (!target)
            return true;
        ChromeLayout const chrome = layout_chrome();
        bindings::MouseInit init;
        init.button = 2;
        init.client_x = static_cast<int>(std::lround(to_css_px(view ? px : static_cast<float>(x - chrome.content.x))));
        init.client_y = static_cast<int>(std::lround(to_css_px(
            view ? py - static_cast<float>(view->scroll_y) : static_cast<float>(y - chrome.content.y))));
        dom::Element& element = const_cast<dom::Element&>(*target);
        script_started = std::chrono::steady_clock::now();
        realm->dispatch_mouse_event(element, "mousedown", init);
        bool const proceed = realm->dispatch_mouse_event(element, "contextmenu", init);
        ensure_fresh(tab);
        dirty.mark();
        return proceed;
    }

    // The menu for what is at a window point of the content: a link, a
    // picture, a selection or a field each bring their items, the page its
    // own when none of them is there, and Inspect closes every one.
    // `regardless` is the reader's Shift: the menu shows whatever the page
    // said.
    void open_content_menu(int x, int y, bool regardless)
    {
        Tab* const tab = active_tab();
        if (!tab)
            return;
        blur_address();
        blur_find();
        if (pages_in_engines) {
            auto const [px, py] = to_page(x, y);
            ask(*tab, [px, py, regardless](Browser& shell) { shell.m_impl->open_content_menu(px, py, regardless); });
            return;
        }
        bool const allowed = page_allows_menu(*tab, x, y);
        if (!tab->document || (!allowed && !regardless))
            return;
        update_hover(x, y); // the page may have changed under the pointer
        std::vector<MenuItem> items;
        bool specific = false;
        if (hover_link) {
            net::Url const url = *hover_link;
            bool const opens = is_navigable_scheme(url.scheme);
            items.push_back(menu_item("Open link in new tab", {}, [this, url] { open_in_new_tab(url); }, opens));
            if (!containers.empty()) {
                MenuItem in_container = menu_item("Open link in new container tab", {}, {}, opens);
                in_container.children = container_items(
                    [this, url](std::string const& name) { open_tab_beside(name, url, active, false); });
                items.push_back(std::move(in_container));
            }
            items.push_back({});
            items.push_back(menu_item("Copy link address", {}, [this, url] { write_clipboard(url.serialize()); }));
            specific = true;
        }
        if (std::optional<net::Url> const picture = picture_under(x, y)) {
            net::Url const url = *picture;
            items.push_back({});
            items.push_back(menu_item("Open image in new tab", {}, [this, url] { open_in_new_tab(url); }));
            items.push_back(menu_item("Copy image address", {}, [this, url] { write_clipboard(url.serialize()); }));
            items.push_back(menu_item("Save image", {}, [this, url] { save_picture(url); }, !downloads_directory.empty()));
            specific = true;
        }
        dom::Element const* const control = control_at(x, y);
        bool const field = control && layout::is_text_kind(layout::control_kind(*control))
            && !control->has_attribute("disabled");
        if (field) {
            // A right click in a field it does not have the focus puts the
            // caret there, as a left one does; in the focused one the
            // selection stays: the menu is about it.
            if (tab->controls.focused != control)
                press_in_text_control(*tab, x, y, false);
            field_drag.reset();
            activate_control(*control);
            // A misspelled word under the pointer: the dictionary's spellings of
            // it first, then "Add to dictionary", as every engine offers them.
            if (spell && spell->ready() && !control->has_attribute("readonly")) {
                std::optional<std::size_t> const at = field_index_at(*tab, *control, x, y);
                layout::ControlState const& state = state_of(*tab, *control);
                for (auto const& [start, end] : state.misspelled) {
                    if (!at || *at < start || *at > end)
                        continue;
                    std::u32string const word = field_text(*tab, *control).substr(start, end - start);
                    std::vector<std::u32string> const spellings = spell->suggest(word);
                    for (std::u32string const& spelling : spellings) {
                        std::size_t const from = start;
                        std::size_t const to = end;
                        items.push_back(menu_item(utf8_of(spelling), {}, [this, from, to, spelling] {
                            if (Tab* const with_control = tab_with_focused_control())
                                field_edit(*with_control, *with_control->controls.focused, "insertReplacementText", from, to, spelling);
                        }));
                    }
                    if (spellings.empty())
                        items.push_back(menu_item("No spelling suggestions", {}, [] {}, false));
                    items.push_back(menu_item("Add to dictionary", {}, [this, word] {
                        spell->add_word(word);
                        for (Tab& each : tabs) {
                            if (each.document && each.controls.focused)
                                spell_check_control(each, *each.controls.focused);
                        }
                    }));
                    items.push_back({});
                    break;
                }
            }
            bool const locked = control->has_attribute("readonly");
            bool const can_paste = clipboard_has_something() && !locked;
            // What there is to cut or copy is the selected text (a
            // password's never).
            std::optional<std::string> const chosen = selected_in_control(*tab);
            bool const can_copy = chosen && !chosen->empty();
            bool const has_value = !layout::control_value(*control, &tab->controls).empty();
            items.push_back({});
            items.push_back(menu_item("Cut", "Ctrl+X", [this] { cut_in_control(); }, can_copy && !locked));
            items.push_back(menu_item("Copy", "Ctrl+C", [this] { copy_selection(); }, can_copy));
            items.push_back(menu_item("Paste", "Ctrl+V", [this] { paste(); }, can_paste));
            items.push_back({});
            items.push_back(menu_item("Select all", "Ctrl+A", [this] {
                if (Tab* const with_control = tab_with_focused_control())
                    select_all_in_control(*with_control);
            }, has_value));
            if (spell_checked(*control))
                add_spelling_rows(items);
            specific = true;
        } else if (std::optional<EditingFocus> const editing = editing_focus(*tab)) {
            // A misspelled word under the pointer: its spellings, then "Add to
            // dictionary", as in a field.
            refresh_editor_spelling(*tab);
            if (std::optional<EditingSurface> const surface = spell ? surface_of(*tab, editing->frame) : std::nullopt) {
                ChromeLayout const c = layout_chrome();
                float const px = static_cast<float>(x - c.content.x) - surface->x;
                float const py = static_cast<float>(y - c.content.y + tab->scroll_y) - surface->y;
                std::optional<TextPosition> const at = position_at(*surface->runs, px, py);
                std::optional<std::pair<dom::Node*, std::uint32_t>> const point = at ? dom_point_of(*surface->runs, *at) : std::nullopt;
                for (Tab::EditorMisspelling const& wrong : tab->editor_misspelled) {
                    if (!point || point->first != wrong.node || point->second < wrong.from || point->second > wrong.to)
                        continue;
                    std::u32string const word = wrong.word;
                    std::vector<std::u32string> const spellings = spell->suggest(word);
                    for (std::u32string const& spelling : spellings) {
                        items.push_back(menu_item(utf8_of(spelling), {}, [this, node = wrong.node, from = wrong.from, to = wrong.to, spelling] {
                            Tab* const front = active_tab();
                            std::optional<EditingFocus> const now = front ? editing_focus(*front) : std::nullopt;
                            if (!now)
                                return;
                            // Still a misspelling of the editor as it is now
                            // (and so a node still in it).
                            refresh_editor_spelling(*front);
                            bool const still = std::any_of(front->editor_misspelled.begin(), front->editor_misspelled.end(),
                                [&](Tab::EditorMisspelling const& m) { return m.node == node && m.from == from && m.to == to; });
                            if (!still)
                                return;
                            script_started = std::chrono::steady_clock::now();
                            dom::Node& text = const_cast<dom::Node&>(*node);
                            now->realm->set_selection(text, from, text, to);
                            now->realm->edit("insertReplacementText", utf8_of(spelling));
                            edited(*front);
                        }));
                    }
                    if (spellings.empty())
                        items.push_back(menu_item("No spelling suggestions", {}, [] {}, false));
                    items.push_back(menu_item("Add to dictionary", {}, [this, word] {
                        spell->add_word(word);
                        for (Tab& each : tabs) {
                            each.editor_spelled_host = nullptr; // checked again at the next look
                            if (each.document && each.controls.focused)
                                spell_check_control(each, *each.controls.focused);
                        }
                        dirty.mark();
                    }));
                    items.push_back({});
                    break;
                }
            }
            // A rich editor's menu: what its keys do, as every browser offers.
            bool const has_selection = !selected_text(*tab).empty();
            bool const can_paste = clipboard_has_something();
            auto const chord = [this](char32_t letter, bool shift) {
                KeyEvent key;
                key.key = Key::Letter;
                key.letter = letter;
                key.ctrl = true;
                key.shift = shift;
                if (Tab* const active_one = active_tab())
                    editing_key(*active_one, key);
            };
            items.push_back({});
            items.push_back(menu_item("Cut", "Ctrl+X", [chord] { chord(U'X', false); }, has_selection));
            items.push_back(menu_item("Copy", "Ctrl+C", [this] { copy_selection(); }, has_selection));
            items.push_back(menu_item("Paste", "Ctrl+V", [chord] { chord(U'V', false); }, can_paste));
            items.push_back(menu_item("Paste as plain text", "Ctrl+Shift+V", [chord] { chord(U'V', true); }, can_paste));
            items.push_back({});
            items.push_back(menu_item("Select all", "Ctrl+A", [chord] { chord(U'A', false); }));
            if (editor_spell_checked(*editing->host))
                add_spelling_rows(items);
            specific = true;
        } else if (!selected_text(*tab).empty()) {
            items.push_back({});
            items.push_back(menu_item("Copy", "Ctrl+C", [this] { copy_selection(); }));
            specific = true;
        }
        if (!specific) {
            items.push_back(menu_item("Back", "Alt+Left", [this] { go(-1); }, can_go(-1)));
            items.push_back(menu_item("Forward", "Alt+Right", [this] { go(+1); }, can_go(+1)));
            items.push_back(menu_item("Reload", "Ctrl+R", [this] { reload(); }));
            items.push_back({});
            items.push_back(menu_item("Select all", "Ctrl+A", [this] {
                if (Tab* const current = active_tab())
                    select_all_text(*current);
            }, !tab->runs.empty()));
            items.push_back({});
            items.push_back(menu_item("View page source", "Ctrl+U", [this] { view_source(); }, can_view_source()));
        }
        // The point the reader asked about, as the page's own coordinates:
        // the panel opening moves the content's bottom edge, never its top.
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        items.push_back({});
        items.push_back(menu_item("Inspect", "F12", [this, point] {
            if (!devtools_open)
                toggle_devtools();
            Tab* const current = active_tab();
            if (current && point)
                inspect_page_point(*current, point->first, point->second);
        }, point.has_value()));
        open_menu(std::move(items), x + 1, y + 1);
    }

    void reload_tab(std::size_t index)
    {
        if (index >= tabs.size())
            return;
        if (HistoryEntry const* const entry = tabs[index].current())
            queue(index, entry->url, Mode::Reload);
    }

    // Every tab but one closes, from the far end so the indices hold.
    void close_other_tabs(std::size_t keep)
    {
        if (keep >= tabs.size())
            return;
        // A pinned tab is not one of "the others": it closes when it is
        // asked to itself, and not in passing.
        for (std::size_t i = tabs.size(); i-- > 0;) {
            if (i != keep && !tabs[i].pinned)
                close_tab(i);
        }
    }

    void close_tabs_after(std::size_t index)
    {
        for (std::size_t i = tabs.size(); i-- > index + 1;) {
            if (!tabs[i].pinned)
                close_tab(i);
        }
    }

    // Whether "close the others" / "close those to the right" would close
    // anything: a tab that is not pinned, elsewhere than `index` / after it.
    bool closable_besides(std::size_t index, bool after_only) const
    {
        for (std::size_t i = after_only ? index + 1 : 0; i < tabs.size(); ++i) {
            if (i != index && !tabs[i].pinned)
                return true;
        }
        return false;
    }

    void open_tab_menu(std::size_t index, int x, int y)
    {
        if (index >= tabs.size())
            return;
        std::vector<MenuItem> items;
        items.push_back(menu_item("New tab", "Ctrl+T", [this] { new_tab(); }));
        items.push_back({});
        items.push_back(menu_item("Reload tab", "Ctrl+R", [this, index] { reload_tab(index); }));
        items.push_back(menu_item("Duplicate tab", {}, [this, index] { duplicate_tab(index); }));
        bool const pinned = tabs[index].pinned;
        items.push_back(menu_item(pinned ? "Unpin tab" : "Pin tab", {}, [this, index, pinned] { set_pinned(index, !pinned); }));
        items.push_back({});
        items.push_back(menu_item("Close tab", "Ctrl+W", [this, index] { close_tab(index); }));
        items.push_back(menu_item("Close other tabs", {}, [this, index] { close_other_tabs(index); },
            closable_besides(index, false)));
        items.push_back(menu_item("Close tabs to the right", {}, [this, index] { close_tabs_after(index); },
            closable_besides(index, true)));
        items.push_back({});
        items.push_back(menu_item("Reopen closed tab", "Ctrl+Shift+T", [this] { reopen_closed_tab(); },
            !closed_tabs.empty()));
        open_menu(std::move(items), x + 1, y + 1);
    }

    // The address bar's text, whole, to the clipboard and out of the bar.
    void cut_address()
    {
        if (address.empty())
            return;
        platform::write_clipboard_text(address);
        address.clear();
        caret = 0;
        select_all = false;
        dirty.mark();
    }

    void open_address_menu(int x, int y)
    {
        blur_find();
        focus_address(true);
        std::optional<std::string> const clipboard = platform::read_clipboard_text();
        bool const can_paste = clipboard && !clipboard->empty();
        bool const has_text = !address.empty();
        std::vector<MenuItem> items;
        items.push_back(menu_item("Cut", "Ctrl+X", [this] { cut_address(); }, has_text));
        items.push_back(menu_item("Copy", "Ctrl+C", [this] { copy_selection(); }, has_text));
        items.push_back(menu_item("Paste", "Ctrl+V", [this] { paste(); }, can_paste));
        items.push_back(menu_item("Paste and go", {}, [this] {
            std::optional<std::string> const text = platform::read_clipboard_text();
            if (!text || trim(*text).empty())
                return;
            blur_address();
            navigate(*text);
        }, can_paste));
        items.push_back({});
        items.push_back(menu_item("Select all", "Ctrl+A", [this] { focus_address(true); }, has_text));
        open_menu(std::move(items), x + 1, y + 1);
    }

    // The window's main menu, hung from its button's right end.
    void open_main_menu()
    {
        ChromeLayout const c = layout_chrome();
        std::vector<MenuItem> items;
        // A newer release, when the daily check was told of one: first, and
        // set off from the rest. It opens the release's page; nothing is
        // downloaded.
        if (!newer_version.empty()) {
            items.push_back(menu_item("Sashfold " + newer_version + (update_waits ? " installs at the next start" : " is out"), {}, [this] {
                if (std::optional<net::Url> const page = net::parse_url(release_page_address(newer_version)))
                    open_in_new_tab(*page);
            }));
            items.push_back(MenuItem {});
        }
        items.push_back(menu_item("New tab", "Ctrl+T", [this] { new_tab(); }));
        if (!containers.empty()) {
            MenuItem in_container = menu_item("New container tab", {}, {});
            in_container.children = container_items([this](std::string const& name) { new_tab_in(name); });
            items.push_back(std::move(in_container));
        }
        items.push_back({});
        items.push_back(menu_item("Find in page", "Ctrl+F", [this] { open_find(); }));
        MenuItem reader = menu_item("Reader mode", {}, [this] { toggle_reader(); }, reader_available());
        if (Tab const* const tab = active_tab(); tab && tab->current())
            reader.checked = tab->current()->url.scheme == "reader";
        items.push_back(std::move(reader));
        {
            MenuItem marks = menu_item("Bookmarks", {}, {});
            marks.children.push_back(menu_item(page_bookmarked() ? "Remove this page's bookmark" : "Bookmark this page", "Ctrl+D",
                [this] { bookmark_page(); }, can_bookmark_page()));
            MenuItem shown = menu_item("Show the bookmarks bar", "Ctrl+Shift+B", [this] { toggle_bookmarks_bar(); });
            shown.checked = bookmarks.bar_mode() != BookmarksBarMode::Never;
            marks.children.push_back(std::move(shown));
            marks.children.push_back(menu_item("Manage bookmarks", "Ctrl+Shift+O", [this] { open_bookmarks_page(); }));
            if (!bookmarks.bar().children.empty()) {
                marks.children.push_back({});
                for (MenuItem& item : bookmark_menu_items(bookmarks.bar().children, 0))
                    marks.children.push_back(std::move(item));
            }
            if (!bookmarks.other().children.empty()) {
                marks.children.push_back({});
                for (MenuItem& item : bookmark_menu_items(bookmarks.other().children, 0))
                    marks.children.push_back(std::move(item));
            }
            items.push_back(std::move(marks));
        }
        items.push_back({});
        if (!theme_presets.empty()) {
            MenuItem themes = menu_item("Themes", {}, {});
            for (Browser::ThemePreset const& preset : theme_presets) {
                MenuItem item = menu_item(preset.name, {}, [this, path = preset.path] { put_on_theme(path); });
                item.checked = preset.name == base_theme.name;
                themes.children.push_back(std::move(item));
            }
            themes.children.push_back({});
            themes.children.push_back(menu_item("More themes\xe2\x80\xa6", {}, [this] { open_themes_page(); }));
            items.push_back(std::move(themes));
        }
        // What the reader has said of each site's notifications, to be
        // changed or taken back: a row a site, there once one has an answer.
        if (!notification_sites.empty()) {
            MenuItem notifications = menu_item("Notifications", {}, {});
            for (auto const& [site, allowed] : notification_sites) {
                MenuItem row = menu_item(site_shown(site) + (allowed ? ": allowed" : ": blocked"), {}, {});
                MenuItem allow = menu_item("Allow", {}, [this, site] { set_notification_site(site, true); });
                allow.checked = allowed;
                MenuItem block = menu_item("Block", {}, [this, site] { set_notification_site(site, false); });
                block.checked = !allowed;
                row.children.push_back(std::move(allow));
                row.children.push_back(std::move(block));
                row.children.push_back(menu_item("Ask again", {}, [this, site] { set_notification_site(site, std::nullopt); }));
                notifications.children.push_back(std::move(row));
            }
            items.push_back(std::move(notifications));
        }
        // The switch for a graphics driver that decodes video badly: videos
        // opened after it is turned are decoded the other way.
        {
            MenuItem hardware = menu_item("Hardware video decoding", {}, [this] {
                media::set_hardware_video_decoding(!media::hardware_video_decoding());
                hardware_video_changed = true;
            });
            hardware.checked = media::hardware_video_decoding();
            items.push_back(std::move(hardware));
        }
        // Global Privacy Control: the requests from here on carry it, or not.
        {
            MenuItem gpc = menu_item("Tell sites not to sell or share my data", {}, [this] {
                net::set_global_privacy_control(!net::global_privacy_control());
                privacy_control_changed = true;
            });
            gpc.checked = net::global_privacy_control();
            items.push_back(std::move(gpc));
        }
        // A plugged-in security key's PIN and passkeys; not while a page's
        // request has the keys.
        items.push_back(menu_item("Security keys", {}, [this] { key_settings.open(); }, security_keys->active() == 0));
        items.push_back(menu_item("Command palette", "Ctrl+Shift+P", [this] { open_palette({}); }));
        items.push_back({});
        MenuItem devtools = menu_item("Developer tools", "F12", [this] { toggle_devtools(); });
        devtools.checked = devtools_open;
        items.push_back(std::move(devtools));
        items.push_back(menu_item("View page source", "Ctrl+U", [this] { view_source(); }, can_view_source()));
        items.push_back({});
        items.push_back(menu_item("About Sashfold", {}, [this] {
            if (std::optional<net::Url> const about = net::parse_url("about:sashfold"))
                open_tab_in({}, *about);
        }));
        items.push_back(menu_item("Quit", "Ctrl+Shift+Q", [this] { window_request = Browser::WindowRequest::Close; }));
        open_menu(std::move(items), c.menu_button.right(), c.menu_button.bottom() + theme.border_width, true);
        main_menu_open = !menus.empty();
    }

    // The menu the keyboard asks for — the Menu key, Shift+F10 — belongs
    // to whatever has the focus: the address bar, a field, else the page
    // at its top corner.
    void open_menu_by_keyboard()
    {
        ChromeLayout const c = layout_chrome();
        if (address_focus) {
            open_address_menu(c.address.x + theme.padding, c.address.bottom());
        } else if (std::optional<Rect> const field = tab_with_focused_control() ? text_input_area() : std::nullopt;
                   field && c.content.contains(field->x, field->y)) {
            open_content_menu(field->x, field->y, false);
        } else {
            open_content_menu(c.content.x + theme.padding, c.content.y + theme.padding, false);
        }
    }

    // A right click: the menu of what it landed on.
    void open_menu_at(int x, int y, bool regardless)
    {
        hints_active = false;
        if (palette_open) {
            close_palette(); // a press outside it, as any other
            return;
        }
        switch (hover) {
        case Hover::Tab:
        case Hover::TabClose: open_tab_menu(hover_index, x, y); break;
        case Hover::Address: open_address_menu(x, y); break;
        case Hover::Bookmark: open_bookmark_menu(hover_index, x, y); break;
        case Hover::Star:
        case Hover::BookmarksOverflow:
        case Hover::BookmarksBar: open_bookmarks_bar_menu(x, y); break;
        case Hover::Content: open_content_menu(x, y, regardless); break;
        default: break;
        }
    }

    // --- Input ---------------------------------------------------------------------

    // --- Selection ---------------------------------------------------------------------

    static void gather_runs(layout::Fragment const& fragment, std::vector<layout::TextRun const*>& out)
    {
        for (layout::TextRun const& run : fragment.runs)
            out.push_back(&run);
        for (layout::Fragment const& child : fragment.children)
            gather_runs(child, out);
    }

    // The code point offset in a run nearest to page x.
    static std::size_t offset_at(layout::TextRun const& run, float px)
    {
        std::size_t best = 0;
        float best_distance = std::fabs(run.x - px);
        for (std::size_t i = 1; i <= run.text.size(); ++i) {
            float const distance = std::fabs(run.x + prefix_width(run, i) - px);
            if (distance < best_distance) {
                best = i;
                best_distance = distance;
            }
        }
        return best;
    }

    // The text position nearest to a page point: inside the run under it,
    // else the nearest run on its line, else the end of the nearest line
    // above, else the very start.
    static std::optional<TextPosition> position_at(std::vector<layout::TextRun const*> const& runs, float px, float py)
    {
        if (runs.empty())
            return std::nullopt;
        std::optional<std::size_t> same_line;
        float same_line_distance = 0;
        std::optional<std::size_t> above;
        float above_bottom = 0;
        for (std::size_t i = 0; i < runs.size(); ++i) {
            layout::TextRun const& run = *runs[i];
            // Inert text cannot be selected: a press or a drag finds the text around it.
            if (run.text.empty() || (run.style && run.style->inert))
                continue;
            text::FaceMetrics const metrics = run_metrics(run);
            float const top = run.baseline_y - metrics.ascent;
            float const bottom = run.baseline_y + metrics.descent;
            if (py >= top && py < bottom) {
                if (px >= run.x && px < run.x + run.width)
                    return TextPosition { i, offset_at(run, px) };
                float const distance = px < run.x ? run.x - px : px - (run.x + run.width);
                if (!same_line || distance < same_line_distance) {
                    same_line = i;
                    same_line_distance = distance;
                }
            } else if (bottom <= py && (!above || bottom >= above_bottom)) {
                above = i;
                above_bottom = bottom;
            }
        }
        if (same_line) {
            layout::TextRun const& run = *runs[*same_line];
            return TextPosition { *same_line, px < run.x ? 0 : run.text.size() };
        }
        if (above)
            return TextPosition { *above, runs[*above]->text.size() };
        return TextPosition { 0, 0 };
    }

    // Whether a run's text can be selected (user-select, css-ui-4 §6.1).
    static bool selectable(layout::TextRun const& run) { return !run.style || run.style->selectable(); }

    // The runs of the outermost element around a run that is selected as a
    // whole (user-select: all), as a selection; none when the run is not in
    // one.
    static std::optional<Selection> whole_element_selection(std::vector<layout::TextRun const*> const& runs,
        css::StyleMap const& styles, std::size_t index)
    {
        if (index >= runs.size() || !runs[index]->style || runs[index]->style->user_select_used != css::UserSelect::All)
            return std::nullopt;
        auto const all = [&styles](dom::Node const* node) {
            if (!node || !node->is_element())
                return false;
            auto const it = styles.find(static_cast<dom::Element const*>(node));
            return it != styles.end() && it->second.user_select_used == css::UserSelect::All;
        };
        dom::Node const* root = runs[index]->element;
        while (root && all(root->parent()))
            root = root->parent();
        if (!root)
            return std::nullopt;
        auto const inside = [root](layout::TextRun const& run) {
            for (dom::Node const* node = run.element; node; node = node->parent()) {
                if (node == root)
                    return true;
            }
            return false;
        };
        std::size_t first = index;
        while (first > 0 && inside(*runs[first - 1]))
            --first;
        std::size_t last = index;
        while (last + 1 < runs.size() && inside(*runs[last + 1]))
            ++last;
        return Selection { TextPosition { first, 0 }, TextPosition { last, runs[last]->text.size() } };
    }

    // The word at a position (UAX #29, as a text field's double press): over
    // the runs of its line together, so a word split between elements is
    // one word.
    static Selection word_selection(std::vector<layout::TextRun const*> const& runs, TextPosition at)
    {
        if (at.run >= runs.size())
            return Selection { at, at };
        float const baseline = runs[at.run]->baseline_y;
        std::size_t first = at.run;
        while (first > 0 && runs[first - 1]->baseline_y == baseline)
            --first;
        std::size_t last = at.run;
        while (last + 1 < runs.size() && runs[last + 1]->baseline_y == baseline)
            ++last;
        std::u32string line;
        std::vector<std::size_t> starts;
        for (std::size_t i = first; i <= last; ++i) {
            starts.push_back(line.size());
            line += runs[i]->text;
        }
        std::size_t const offset = starts[at.run - first] + std::min(at.offset, runs[at.run]->text.size());
        auto const [from, to] = field_edit::word_at(line, offset);
        // Back from an index of the joined line to a run and an offset in it.
        auto const place = [&](std::size_t index, bool is_end) {
            for (std::size_t i = last + 1; i-- > first;) {
                std::size_t const start = starts[i - first];
                if (index > start || (index == start && !is_end) || i == first)
                    return TextPosition { i, std::min(index - start, runs[i]->text.size()) };
            }
            return TextPosition { first, 0 };
        };
        return Selection { place(from, false), place(to, true) };
    }

    // The paragraph around a run: the runs of the nearest element around it
    // that is not an inline box.
    static Selection paragraph_selection(std::vector<layout::TextRun const*> const& runs, css::StyleMap const& styles,
        std::size_t index)
    {
        if (index >= runs.size())
            return Selection {};
        dom::Node const* block = runs[index]->element;
        while (block && block->is_element()) {
            auto const it = styles.find(static_cast<dom::Element const*>(block));
            if (it != styles.end() && it->second.display != css::Display::Inline && it->second.display != css::Display::Contents)
                break;
            block = block->parent();
        }
        auto const inside = [block](layout::TextRun const& run) {
            for (dom::Node const* node = run.element; node; node = node->parent()) {
                if (node == block)
                    return true;
            }
            return false;
        };
        std::size_t first = index;
        while (first > 0 && inside(*runs[first - 1]))
            --first;
        std::size_t last = index;
        while (last + 1 < runs.size() && inside(*runs[last + 1]))
            ++last;
        return Selection { TextPosition { first, 0 }, TextPosition { last, runs[last]->text.size() } };
    }

    static std::pair<TextPosition, TextPosition> ordered(Selection const& selection)
    {
        if (selection.focus < selection.anchor)
            return { selection.focus, selection.anchor };
        return { selection.anchor, selection.focus };
    }

    // The runs a tab's selection indexes: the frame's it is in, else the page's.
    static std::vector<layout::TextRun const*> const& runs_of(Tab const& tab)
    {
        if (tab.selection_frame) {
            if (FrameView const* const view = view_of(tab, tab.selection_frame))
                return view->runs;
        }
        return tab.runs;
    }

    // The selected text: each run's slice, lines separated by newlines.
    static std::string selected_text(Tab const& tab)
    {
        std::vector<layout::TextRun const*> const& runs = runs_of(tab);
        if (!tab.selection || runs.empty())
            return {};
        auto const [start, end] = ordered(*tab.selection);
        std::string out;
        std::optional<float> last_baseline;
        for (std::size_t i = start.run; i <= end.run && i < runs.size(); ++i) {
            layout::TextRun const& run = *runs[i];
            if (!selectable(run))
                continue; // user-select: none: neither shown selected nor copied
            std::size_t const from = i == start.run ? std::min(start.offset, run.text.size()) : 0;
            std::size_t const to = i == end.run ? std::min(end.offset, run.text.size()) : run.text.size();
            if (to <= from)
                continue;
            if (last_baseline && run.baseline_y != *last_baseline)
                out += '\n';
            last_baseline = run.baseline_y;
            out += to_utf8(std::u32string_view(run.text).substr(from, to - from));
        }
        return out;
    }

    // A position one code point along, crossing into the next or previous
    // run past a run's ends.
    static TextPosition step(Tab const& tab, TextPosition position, int direction)
    {
        std::vector<layout::TextRun const*> const& runs = runs_of(tab);
        std::size_t const size = runs[position.run]->text.size();
        if (direction > 0) {
            if (position.offset < size) {
                ++position.offset;
            } else if (position.run + 1 < runs.size()) {
                ++position.run;
                position.offset = std::min<std::size_t>(1, runs[position.run]->text.size());
            }
        } else {
            if (position.offset > 0) {
                --position.offset;
            } else if (position.run > 0) {
                --position.run;
                std::size_t const previous = runs[position.run]->text.size();
                position.offset = previous > 0 ? previous - 1 : 0;
            }
        }
        return position;
    }

    // The position on the line above or below, at the same x.
    static std::optional<TextPosition> line_step(Tab const& tab, TextPosition position, int direction)
    {
        std::vector<layout::TextRun const*> const& runs = runs_of(tab);
        layout::TextRun const& run = *runs[position.run];
        float const x = run.x + prefix_width(run, position.offset);
        std::optional<float> target;
        for (layout::TextRun const* const other : runs) {
            if (other->text.empty())
                continue;
            float const baseline = other->baseline_y;
            bool const candidate = direction > 0 ? baseline > run.baseline_y : baseline < run.baseline_y;
            if (!candidate)
                continue;
            if (!target || (direction > 0 ? baseline < *target : baseline > *target))
                target = baseline;
        }
        if (!target)
            return std::nullopt;
        return position_at(runs, x, *target);
    }

    // The first or last position on the line a position sits on.
    static TextPosition line_end(Tab const& tab, TextPosition position, bool end)
    {
        std::vector<layout::TextRun const*> const& runs = runs_of(tab);
        float const baseline = runs[position.run]->baseline_y;
        std::size_t index = position.run;
        if (end) {
            while (index + 1 < runs.size() && runs[index + 1]->baseline_y == baseline)
                ++index;
            return TextPosition { index, runs[index]->text.size() };
        }
        while (index > 0 && runs[index - 1]->baseline_y == baseline)
            --index;
        return TextPosition { index, 0 };
    }

    // Drops the selection; a frame that showed it is painted again without it.
    void clear_selection(Tab& tab)
    {
        dom::Element const* const previous = tab.selection_frame;
        tab.selection.reset();
        tab.selection_frame = nullptr;
        tab.selection_view.reset();
        selecting = false;
        if (previous)
            repaint_frames(tab, frames_to(tab, previous));
        dirty.mark();
    }

    // A selection begins under the pointer, in one document: the page's, or
    // the frame's the pointer is over.
    void start_selection(Tab& tab, int x, int y)
    {
        clear_selection(tab);
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        if (!point)
            return;
        std::vector<FrameStep> const chain = frames_at(tab, point->first, point->second);
        bool const in_frame = !chain.empty();
        std::vector<layout::TextRun const*> const& runs = in_frame ? chain.back().view->runs : tab.runs;
        float const at_x = in_frame ? chain.back().x : point->first;
        float const at_y = in_frame ? chain.back().y : point->second;
        if (unselectable_at(in_frame ? chain.back().view->layout.root : tab.layout.root,
                in_frame ? chain.back().view->styles : tab.styles, at_x, at_y))
            return;
        std::optional<TextPosition> const position = position_at(runs, at_x, at_y);
        if (!position)
            return;
        tab.selection = Selection { *position, *position };
        // A second press in a short while, where the first was, selects the
        // word there; a third, the paragraph (as every engine does).
        auto const now = std::chrono::steady_clock::now();
        int const slop = static_cast<int>(std::lround(4 * scale));
        bool const again = page_press && now - page_press->at < std::chrono::milliseconds(500)
            && std::abs(x - page_press->x) <= slop && std::abs(y - page_press->y) <= slop;
        int const count = again ? std::min(page_press->count + 1, 3) : 1;
        page_press = PagePress { now, x, y, count };
        css::StyleMap const& styles = in_frame ? chain.back().view->styles : tab.styles;
        bool unit = false;
        if (count == 2) {
            tab.selection = word_selection(runs, *position);
            unit = true;
        } else if (count == 3) {
            tab.selection = paragraph_selection(runs, styles, position->run);
            unit = true;
        }
        // In an element whose text is selected as a whole (user-select: all),
        // a press selects all of it: the outermost such element's runs.
        if (std::optional<Selection> const whole = whole_element_selection(runs, styles, position->run)) {
            tab.selection = *whole;
            unit = true;
        }
        if (!in_frame)
            push_selection(tab);
        if (in_frame) {
            FrameStep const& step = chain.back();
            tab.selection_frame = step.container;
            if (auto const it = step.holder->find(step.container); it != step.holder->end())
                tab.selection_view = it->second.view;
        }
        // A word, a paragraph or a whole element stays selected: the press is
        // not the start of a drag that would put the focus under the pointer.
        selecting = !unit;
        dirty.mark();
    }

    void mouse_move(int x, int y)
    {
        if (builtin_chooser) {
            builtin_chooser->layout(layout_chrome().content, chooser_look());
            builtin_chooser->mouse_move(x, y);
            dirty.mark();
            return;
        }
        if (front_key_sheet() && (key_sheet.bounds().contains(x, y) || layout_chrome().content.contains(x, y))) {
            key_sheet.mouse_move(x, y);
            dirty.mark();
            return;
        }
        if (key_settings_up() && (key_settings.bounds().contains(x, y) || layout_chrome().content.contains(x, y))) {
            key_settings.mouse_move(x, y);
            dirty.mark();
            return;
        }
        update_hover(x, y);
        // Out of the window with the button held: a page's drag under way
        // goes on as the desktop's (Wayland and Windows keep a held button's
        // pointer the window's, wherever it goes).
        bool const outside = x < 0 || y < 0 || x >= width || y >= height;
        if (pages_in_engines) {
            // A thumb or a selection being dragged is the page's.
            if ((page_buttons & 2) != 0) {
                auto const [px, py] = to_page(x, y);
                if (outside && drag_out_starter)
                    ask_front([](Browser& page) { page.m_impl->drag_left_window(); });
                else
                    ask_front([px, py](Browser& shell) { shell.mouse_move(px, py); });
            }
            return;
        }
        if (outside && drag_op && !drag_op->external && drag_out_starter) {
            drag_left_window();
            return;
        }
        if (media_drag) {
            if (Tab* const tab = active_tab(); tab && tab->document) {
                if (std::optional<std::pair<float, float>> const point = page_point(x, y))
                    drag_media_controls(*tab, point->first);
                else
                    drag_media_controls(*tab, static_cast<float>(x - layout_chrome().content.x));
            }
            return;
        }
        if (bar_drag) {
            Tab* const tab = active_tab();
            ChromeLayout const c = layout_chrome();
            layout::Fragment const* const box
                = tab ? fragment_for(tab->layout.root, bar_drag->box) : nullptr;
            if (box) {
                // The pointer may leave the bar; the thumb follows it along
                // its own axis all the same, which is what a drag means.
                drag_bar_to(*tab, *box, bar_drag->vertical, bar_drag->grab,
                    static_cast<float>(x - c.content.x),
                    static_cast<float>(y - c.content.y + tab->scroll_y));
            }
            return;
        }
        if (drag_op) {
            drag_moved(x, y);
            return;
        }
        if (field_drag) {
            if (Tab* const tab = active_tab(); tab && tab->document)
                drag_in_text_control(*tab, x, y);
            return;
        }
        if (drag_candidate) {
            int const threshold = static_cast<int>(std::lround(4 * scale));
            if (std::abs(x - drag_candidate->x) >= threshold || std::abs(y - drag_candidate->y) >= threshold) {
                if (begin_drag()) {
                    drag_moved(x, y);
                    return;
                }
            }
        }
        if (!selecting)
            return;
        Tab* const tab = active_tab();
        if (!tab || !tab->selection)
            return;
        // The drag may leave the content area: the point is held to its edges.
        ChromeLayout const c = layout_chrome();
        float const px = static_cast<float>(std::clamp(x, c.content.x, c.content.x + c.content.width - 1)
            - c.content.x);
        float const py = static_cast<float>(std::clamp(y, c.content.y, c.content.y + c.content.height - 1)
            - c.content.y + tab->scroll_y);
        if (tab->selection_frame) {
            // A selection in a frame follows the pointer in that document,
            // past the frame's edges too.
            std::vector<FrameStep> const chain = frames_to(*tab, tab->selection_frame);
            if (chain.empty())
                return;
            auto const [ox, oy] = origin_of(chain);
            if (std::optional<TextPosition> const focus = position_at(chain.back().view->runs, px - ox, py - oy);
                focus && !(*focus == tab->selection->focus)) {
                tab->selection->focus = *focus;
                if (editing_drag)
                    push_selection(*tab); // an editor's: its document's selection too
                repaint_frames(*tab, chain);
            }
            return;
        }
        if (std::optional<TextPosition> const focus = position_at(tab->runs, px, py);
            focus && !(*focus == tab->selection->focus)) {
            tab->selection->focus = *focus;
            push_selection(*tab);
            dirty.mark();
        }
    }

    void mouse_up(int button)
    {
        // The button came up here: no desktop drag holds the pointer (while
        // one does, it is the compositor's), so one handed over and never
        // taken up — refused, or lost — ends with nothing done.
        if (drag_out_open && button == 1)
            drag_out_ended("none");
        if (button == 1 && media_drag) {
            if (Tab* const tab = active_tab())
                release_media_controls(*tab);
            else
                media_drag.reset();
        }
        if (pages_in_engines && (page_buttons & (1 << button)) != 0) {
            page_buttons &= ~(1 << button);
            ask_front([button](Browser& shell) { shell.mouse_up(0, 0, button); });
        }
        if (button == 1 && drag_op) {
            finish_drag();
            drag_candidate.reset();
            pressed_realm = nullptr; // no mouseup or click after a drag
            if (pressed != Hover::None) {
                pressed = Hover::None;
                dirty.mark();
            }
            return;
        }
        if (button == 1 && drag_candidate) {
            // A press in the selection that did not become a drag does now
            // what a press does: the caret, or the selection let go.
            bool const in_selection = drag_candidate->kind == "selection";
            bool const in_field = drag_candidate->field != nullptr;
            drag_candidate.reset();
            if (in_field && !pages_in_engines) {
                if (Tab* const tab = active_tab(); tab && tab->document) {
                    press_in_text_control(*tab, mouse_x, mouse_y, false);
                    field_drag.reset();
                }
            } else
            if (in_selection && !pages_in_engines) {
                if (Tab* const tab = active_tab(); tab && tab->document) {
                    std::optional<PageHit> const hit = page_hit(mouse_x, mouse_y);
                    if (!(hit && hit->element && press_in_editing_host(*tab, *hit->element, mouse_x, mouse_y, false)))
                        clear_selection(*tab);
                }
            }
        }
        if (button == 1 && field_drag) {
            if (Tab* const tab = active_tab(); tab && tab->document)
                end_text_control_drag(*tab);
            field_drag.reset();
        }
        if (button == 1) {
            selecting = false;
            editing_drag = false;
            bar_drag.reset();
            if (pressed != Hover::None) {
                pressed = Hover::None;
                dirty.mark();
            }
        }
        // The button that opened a menu, let go over one of its items after
        // a slide there, chooses it: press, slide, release. A click's own
        // few pixels of travel are no slide — a menu opens with its first
        // item a hair from the pointer, and a shaky click must not choose it.
        if (button == menu_press_button) {
            menu_press_button = 0;
            int const travelled = std::abs(mouse_x - menu_press_x) + std::abs(mouse_y - menu_press_y);
            int const slide = static_cast<int>(std::lround(12 * scale));
            if (!menus.empty() && hover == Hover::MenuRow && travelled >= slide)
                choose_menu_item_at(hover_level, hover_index, false);
        }
        release_on_page(button);
    }

    // The button comes up over the page (the engine's part): pointerup,
    // mouseup and the click, then what the click does — a control
    // pressed, a link followed, with Ctrl a tab of its own — unless the
    // page canceled the click. The realm that heard the press hears the
    // release, over nothing when the pointer has left it.
    void release_on_page(int button)
    {
        if (pages_in_engines || pressed_realm == nullptr)
            return;
        bindings::Realm* const realm = pressed_realm;
        pressed_realm = nullptr;
        Tab* const tab = active_tab();
        if (!tab || !tab->document || !realm_alive(*tab, realm))
            return;
        std::optional<PageHit> const hit = hover == Hover::Content ? page_hit(mouse_x, mouse_y) : std::nullopt;
        bool const same_document = hit && hit->realm == realm;
        bindings::MouseInit init = same_document ? hit->init : bindings::MouseInit {};
        init.button = button == 1 ? 0 : button == 2 ? 1 : 2;
        init.ctrl = press_modifiers.ctrl;
        init.shift = press_modifiers.shift;
        init.alt = press_modifiers.alt;
        // HTML's legacy-pre-activation behavior (§4.10.5.1.15, 16): a check
        // box or radio button under the press is set BEFORE the click event,
        // so a click listener reads the new state (as every framework's
        // form handling does), and set back if the page canceled the click.
        std::optional<PreActivation> pre;
        if (button == 1 && same_document) {
            if (dom::Element const* const control = control_at(mouse_x, mouse_y))
                pre = pre_activate(*tab, *control);
        }
        script_started = std::chrono::steady_clock::now();
        bindings::PointerRelease const release = realm->pointer_released(same_document ? hit->element : nullptr, init);
        ensure_fresh(*tab);
        dirty.mark();
        if (pre && (!release.proceed || !tab->document)) {
            undo_pre_activation(*tab, *pre);
            return;
        }
        if (button != 1 || !release.proceed || !tab->document || !same_document)
            return;
        // A details' summary: it opens or closes, and nothing else is done.
        if (!pre && release.click_target && realm_alive(*tab, realm) && realm->activate_summary_at(*release.click_target)) {
            ensure_fresh(*tab);
            dirty.mark();
            return;
        }
        update_hover(mouse_x, mouse_y); // the page may have changed under the pointer
        if (pre) {
            finish_pre_activation(*tab, *pre);
        } else if (dom::Element const* const control = control_at(mouse_x, mouse_y)) {
            activate_control(*control);
        } else if (hover_link && press_modifiers.ctrl && is_navigable_scheme(hover_link->scheme)) {
            net::Url const url = *hover_link; // the hover moves with the tabs
            // Ctrl with the click: a tab of its own, behind the page; with
            // Shift as well, in front of it.
            if (press_modifiers.shift)
                open_in_front(url);
            else
                open_in_new_tab(url);
        } else if (hover_link) {
            follow_link();
        }
    }

    void select_all_text(Tab& tab)
    {
        if (tab.runs.empty())
            return;
        clear_selection(tab); // the page's text, whatever frame held one
        tab.selection = Selection { TextPosition { 0, 0 },
            TextPosition { tab.runs.size() - 1, tab.runs.back()->text.size() } };
        dirty.mark();
    }

    // Shift with an arrow, Home or End: the focus moves, the anchor stays.
    bool extend_selection(Tab& tab, KeyEvent const& key)
    {
        if (!tab.selection || tab.runs.empty())
            return false;
        TextPosition const focus = tab.selection->focus;
        std::optional<TextPosition> next;
        switch (key.key) {
        case Key::Left: next = step(tab, focus, -1); break;
        case Key::Right: next = step(tab, focus, +1); break;
        case Key::Up: next = line_step(tab, focus, -1); break;
        case Key::Down: next = line_step(tab, focus, +1); break;
        case Key::Home: next = line_end(tab, focus, false); break;
        case Key::End: next = line_end(tab, focus, true); break;
        default: return false;
        }
        if (next && !(*next == focus)) {
            tab.selection->focus = *next;
            if (tab.selection_frame)
                repaint_frames(tab, frames_to(tab, tab.selection_frame));
            dirty.mark();
        }
        return true;
    }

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
    std::optional<EditingSurface> surface_of(Tab& tab, dom::Element const* container)
    {
        if (!container)
            return EditingSurface { &tab.runs, &tab.layout.root, 0, 0, nullptr };
        FrameView* const view = view_of(tab, container);
        std::vector<FrameStep> const chain = frames_to(tab, container);
        if (!view || chain.empty())
            return std::nullopt;
        auto const [x, y] = origin_of(chain);
        return EditingSurface { &view->runs, &view->layout.root, x, y, view };
    }

    // The chords a page never hears, as in every browser: the window's own
    // tabs and windows.
    static bool reserved_chord(KeyEvent const& key)
    {
        if (key.key == Key::Tab || key.key == Key::PageUp || key.key == Key::PageDown)
            return true;
        if (key.key != Key::Letter)
            return false;
        char32_t const letter = key.letter >= U'a' && key.letter <= U'z' ? key.letter - 32 : key.letter;
        return letter == U'T' || letter == U'W' || letter == U'N' || (key.shift && letter == U'Q');
    }

    std::optional<EditingFocus> editing_focus(Tab& tab)
    {
        if (!tab.controls.focused || !tab.realm)
            return std::nullopt;
        auto& focused = const_cast<dom::Element&>(*tab.controls.focused);
        bindings::Realm* realm = tab.realm.get();
        dom::Element const* container = nullptr;
        if (&focused.document() != tab.document.get()) {
            // In a frame's document: that frame's realm edits it.
            container = frame_holding_in(tab.frames, focused.document());
            FrameView* const view = container ? view_of(tab, container) : nullptr;
            if (!view || !view->realm)
                return std::nullopt;
            realm = view->realm;
        }
        dom::Element* const host = realm->editing_host(focused);
        if (host != &focused)
            return std::nullopt;
        return EditingFocus { realm, host, container };
    }

    // A node's data counted both ways: UTF-16 code units (the DOM's
    // offsets) and code points (a run's characters).
    static std::uint32_t code_points_in(std::string const& utf8, std::uint32_t units)
    {
        std::uint32_t seen = 0;
        std::uint32_t points = 0;
        for (std::size_t i = 0; i < utf8.size() && seen < units; ++i) {
            auto const byte = static_cast<unsigned char>(utf8[i]);
            if ((byte & 0xC0) == 0x80)
                continue;
            seen += byte >= 0xF0 ? 2 : 1;
            ++points;
        }
        return points;
    }
    static std::uint32_t units_in(std::string const& utf8, std::uint32_t points)
    {
        std::uint32_t seen = 0;
        std::uint32_t units = 0;
        for (std::size_t i = 0; i < utf8.size() && seen < points; ++i) {
            auto const byte = static_cast<unsigned char>(utf8[i]);
            if ((byte & 0xC0) == 0x80)
                continue;
            units += byte >= 0xF0 ? 2 : 1;
            ++seen;
        }
        return units;
    }
    static std::string const& data_of(dom::Node const& node)
    {
        return static_cast<dom::Text const&>(node).data;
    }

    // The place in the document a position in the page's text is.
    static std::optional<std::pair<dom::Node*, std::uint32_t>> dom_point_of(std::vector<layout::TextRun const*> const& runs,
        TextPosition position)
    {
        if (position.run >= runs.size())
            return std::nullopt;
        layout::TextRun const& run = *runs[position.run];
        if (!run.source || !run.source->is_text()) {
            // Text no node holds (a marker, generated content): the next
            // run that has one, at its start.
            for (std::size_t i = position.run + 1; i < runs.size(); ++i) {
                if (runs[i]->source && runs[i]->source->is_text() && !runs[i]->source_reversed)
                    return std::pair { const_cast<dom::Node*>(runs[i]->source),
                        units_in(data_of(*runs[i]->source), runs[i]->source_from) };
            }
            return std::nullopt;
        }
        std::uint32_t const length = static_cast<std::uint32_t>(run.text.size());
        std::uint32_t const offset = std::min<std::uint32_t>(static_cast<std::uint32_t>(position.offset), length);
        std::uint32_t const point = run.source_reversed ? run.source_from + (length - offset) : run.source_from + offset;
        return std::pair { const_cast<dom::Node*>(run.source), units_in(data_of(*run.source), point) };
    }

    // The position in the page's text a place in the document is: in the run
    // drawn from that character of the node; for a place between nodes, the
    // start of the first run after it, or the end of the last before it.
    static std::optional<TextPosition> text_position_of(std::vector<layout::TextRun const*> const& runs, dom::Node const& node,
        std::uint32_t offset)
    {
        if (node.is_text()) {
            std::uint32_t const point = code_points_in(data_of(node), offset);
            std::optional<TextPosition> best;
            for (std::size_t i = 0; i < runs.size(); ++i) {
                layout::TextRun const& run = *runs[i];
                if (run.source != &node)
                    continue;
                std::uint32_t const length = static_cast<std::uint32_t>(run.text.size());
                if (point < run.source_from) {
                    if (!best)
                        best = TextPosition { i, run.source_reversed ? length : 0 };
                    break;
                }
                std::uint32_t const into = std::min(point - run.source_from, length);
                best = TextPosition { i, run.source_reversed ? length - into : into };
                if (point < run.source_from + length)
                    break;
            }
            if (best)
                return best;
            // A node drawn nowhere (all of it collapsed away): as the place
            // before it.
            if (!node.parent())
                return std::nullopt;
            return text_position_of(runs, *node.parent(), node.index());
        }
        // Between nodes: the first run whose node is at or after the place.
        std::vector<dom::Node*> const& children = node.children();
        dom::Node const* const after = offset < children.size() ? children[offset] : nullptr;
        auto const is_at_or_after = [&](dom::Node const& source) {
            if (after) {
                for (dom::Node const* at = &source; at; at = at->parent()) {
                    if (at == after)
                        return true;
                }
                // After `after` in tree order: an ancestor chain that meets
                // the node's children past it.
                for (dom::Node const* at = &source; at && at->parent(); at = at->parent()) {
                    if (at->parent() == &node)
                        return at->index() >= offset;
                }
                return false;
            }
            for (dom::Node const* at = &source; at && at->parent(); at = at->parent()) {
                if (at->parent() == &node)
                    return false;
            }
            return false;
        };
        std::optional<TextPosition> before;
        bool inside = false;
        for (std::size_t i = 0; i < runs.size(); ++i) {
            layout::TextRun const& run = *runs[i];
            if (!run.source)
                continue;
            bool within = false;
            for (dom::Node const* at = run.source; at; at = at->parent()) {
                if (at == &node) {
                    within = true;
                    break;
                }
            }
            if (!within) {
                if (inside)
                    break;
                continue;
            }
            inside = true;
            if (is_at_or_after(*run.source))
                return TextPosition { i, run.source_reversed ? run.text.size() : 0 };
            before = TextPosition { i, run.source_reversed ? 0 : run.text.size() };
        }
        return before;
    }

    static float resolved(css::LengthPercent const& length, float basis)
    {
        switch (length.kind) {
        case css::LengthPercent::Kind::Px: return length.value;
        case css::LengthPercent::Kind::Percent: return length.value / 100 * basis;
        case css::LengthPercent::Kind::Calc: return length.value + length.percent / 100 * basis;
        case css::LengthPercent::Kind::Math: return css::resolve_expression(length.expression, basis);
        default: return 0;
        }
    }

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
    static std::optional<CaretBox> caret_box(EditingSurface const& surface, dom::Node& node, std::uint32_t offset)
    {
        std::vector<layout::TextRun const*> const& runs = *surface.runs;
        bool after_break = false;
        if (!node.is_text() && offset > 0 && offset <= node.children().size()) {
            dom::Node const* const before = node.children()[offset - 1];
            after_break = before->is_element() && static_cast<dom::Element const*>(before)->is_html("br");
        }
        std::optional<TextPosition> position = after_break ? std::nullopt : text_position_of(runs, node, offset);
        // A place before a node of the same block only: a run found in
        // another block is not where an empty line's caret goes.
        if (position && !node.is_text()) {
            dom::Node const* const source = runs[position->run]->source;
            dom::Node const* block = &node;
            while (block && block->is_element() && !fragment_for(*surface.root, static_cast<dom::Element const*>(block)))
                block = block->parent();
            bool same = false;
            for (dom::Node const* at = source; at; at = at->parent()) {
                if (at == &node) {
                    same = true;
                    break;
                }
            }
            if (!same)
                position.reset();
        }
        if (position) {
            layout::TextRun const& run = *runs[position->run];
            text::FaceMetrics const metrics = run_metrics(run);
            float const x = run.x + prefix_width(run, position->offset);
            return CaretBox { x, run.baseline_y - metrics.ascent, metrics.ascent + metrics.descent, run.style->color };
        }
        // No text at the place: the line's start in the nearest box.
        dom::Element const* box_element = node.is_element() ? static_cast<dom::Element const*>(&node) : nullptr;
        if (!box_element && node.parent() && node.parent()->is_element())
            box_element = static_cast<dom::Element const*>(node.parent());
        layout::Fragment const* box = nullptr;
        for (dom::Element const* at = box_element; at && !box; at = at->parent() && at->parent()->is_element() ? static_cast<dom::Element const*>(at->parent()) : nullptr)
            box = fragment_for(*surface.root, at);
        if (!box || !box->style)
            return std::nullopt;
        css::ComputedStyle const& style = *box->style;
        float const size = style.font_size;
        float const line = size * 1.2f;
        float x = box->x + style.border_left.width + resolved(style.padding_left, box->width);
        float top = box->y + style.border_top.width + resolved(style.padding_top, box->width);
        if (after_break) {
            // The line after a <br>: below the last text before it in the box.
            dom::Node const* const br = node.children()[offset - 1];
            float bottom = -1;
            for (layout::TextRun const* run : runs) {
                if (!run->source)
                    continue;
                bool within = false;
                for (dom::Node const* at = run->source; at; at = at->parent()) {
                    if (at == box_element) {
                        within = true;
                        break;
                    }
                }
                if (!within)
                    continue;
                // Only text before the <br>.
                dom::Node const* top_child = run->source;
                while (top_child && top_child->parent() != br->parent())
                    top_child = top_child->parent();
                if (!top_child || top_child->index() > br->index())
                    continue;
                text::FaceMetrics const metrics = run_metrics(*run);
                bottom = std::max(bottom, run->baseline_y + metrics.descent);
            }
            // Each <br> before this one with no text after it adds a line.
            int empty_lines = 0;
            for (std::uint32_t i = offset; i-- > 0;) {
                dom::Node const* const child = node.children()[i];
                if (child->is_element() && static_cast<dom::Element const*>(child)->is_html("br"))
                    ++empty_lines;
                else if (!child->is_text() || !data_of(*child).empty())
                    break;
            }
            if (bottom >= 0)
                top = bottom + static_cast<float>(empty_lines - 1) * line;
            else
                top += static_cast<float>(empty_lines) * line;
        }
        return CaretBox { x, top + (line - size * 1.15f) / 2, size * 1.15f, style.color };
    }

    // The document's selection made the window's: the run positions of its
    // anchor and focus, when both are drawn.
    void pull_selection(Tab& tab)
    {
        if (std::optional<EditingFocus> const in_frame = editing_focus(tab); in_frame && in_frame->frame) {
            pull_frame_selection(tab, *in_frame);
            return;
        }
        if (!tab.realm || tab.selection_frame)
            return;
        // A drag selecting in an editor is the window's to draw while it
        // goes; it is pushed to the document as it moves.
        if (selecting && editing_drag && tab.selection)
            return;
        std::uint64_t const version = tab.realm->selection_version();
        bool const editing = editing_focus(tab).has_value();
        if (!editing && version == tab.selection_seen)
            return;
        tab.selection_seen = version;
        std::optional<bindings::Realm::SelectionPoints> points = tab.realm->selection();
        if (std::optional<EditingFocus> const focused = editing_focus(tab)) {
            // A host given the focus with the selection elsewhere: the caret
            // at the start of its text (HTML §6.6.3's focusing steps).
            bool inside = false;
            for (dom::Node const* at = points ? points->focus : nullptr; at; at = at->parent()) {
                if (at == focused->host) {
                    inside = true;
                    break;
                }
            }
            if (!inside) {
                dom::Node* first = focused->host;
                while (!first->children().empty() && !first->is_text())
                    first = first->children().front();
                if (!first->is_text())
                    first = focused->host;
                focused->realm->set_selection(*first, 0, *first, 0);
                tab.selection_seen = focused->realm->selection_version();
                points = focused->realm->selection();
            }
        }
        if (!points) {
            if (editing)
                tab.selection.reset();
            return;
        }
        std::optional<TextPosition> const anchor = text_position_of(tab.runs, *points->anchor, points->anchor_offset);
        std::optional<TextPosition> const focus = text_position_of(tab.runs, *points->focus, points->focus_offset);
        if (anchor && focus && !(points->anchor == points->focus && points->anchor_offset == points->focus_offset))
            tab.selection = Selection { *anchor, *focus };
        else if (editing || (anchor && focus))
            tab.selection.reset();
    }

    // An editor in a frame: its document's selection made the window's, in
    // the frame's runs, the frame drawn again with its bands.
    void pull_frame_selection(Tab& tab, EditingFocus const& editing)
    {
        // A drag under way is the window's to draw; it is pushed as it goes.
        if (selecting && editing_drag && tab.selection_frame == editing.frame)
            return;
        std::optional<EditingSurface> const surface = surface_of(tab, editing.frame);
        if (!surface)
            return;
        std::optional<bindings::Realm::SelectionPoints> points = editing.realm->selection();
        bool inside = false;
        for (dom::Node const* at = points ? points->focus : nullptr; at; at = at->parent()) {
            if (at == editing.host) {
                inside = true;
                break;
            }
        }
        if (!inside) {
            dom::Node* first = editing.host;
            while (!first->children().empty() && !first->is_text())
                first = first->children().front();
            if (!first->is_text())
                first = editing.host;
            editing.realm->set_selection(*first, 0, *first, 0);
            points = editing.realm->selection();
        }
        std::optional<Selection> const before = tab.selection;
        dom::Element const* const before_frame = tab.selection_frame;
        tab.selection.reset();
        tab.selection_frame = editing.frame;
        tab.selection_view = shared_view_in(tab.frames, editing.frame);
        if (points && !(points->anchor == points->focus && points->anchor_offset == points->focus_offset)) {
            std::optional<TextPosition> const anchor = text_position_of(*surface->runs, *points->anchor, points->anchor_offset);
            std::optional<TextPosition> const focus = text_position_of(*surface->runs, *points->focus, points->focus_offset);
            if (anchor && focus)
                tab.selection = Selection { *anchor, *focus };
        }
        bool const same = before_frame == tab.selection_frame && before.has_value() == tab.selection.has_value()
            && (!before || (before->anchor == tab.selection->anchor && before->focus == tab.selection->focus));
        if (!same)
            repaint_frames(tab, frames_to(tab, editing.frame));
    }

    // The window's selection given to the document, so that the page's
    // getSelection() is what the reader selected.
    void push_selection(Tab& tab)
    {
        if (std::optional<EditingFocus> const in_frame = editing_focus(tab); in_frame && in_frame->frame) {
            // A selection dragged in a frame's editor is its document's.
            FrameView const* const view = tab.selection && tab.selection_frame == in_frame->frame ? view_of(tab, in_frame->frame) : nullptr;
            if (!view)
                return;
            std::optional<std::pair<dom::Node*, std::uint32_t>> const anchor = dom_point_of(view->runs, tab.selection->anchor);
            std::optional<std::pair<dom::Node*, std::uint32_t>> const focus = dom_point_of(view->runs, tab.selection->focus);
            if (!anchor || !focus)
                return;
            script_started = std::chrono::steady_clock::now();
            in_frame->realm->set_selection(*anchor->first, anchor->second, *focus->first, focus->second);
            return;
        }
        if (!tab.realm || tab.selection_frame || !tab.selection)
            return;
        std::optional<std::pair<dom::Node*, std::uint32_t>> const anchor = dom_point_of(tab.runs, tab.selection->anchor);
        std::optional<std::pair<dom::Node*, std::uint32_t>> const focus = dom_point_of(tab.runs, tab.selection->focus);
        if (!anchor || !focus)
            return;
        script_started = std::chrono::steady_clock::now();
        tab.realm->set_selection(*anchor->first, anchor->second, *focus->first, focus->second);
        tab.selection_seen = tab.realm->selection_version();
    }

    // A press in an editing host: the host takes the focus and the caret
    // goes to the place under the pointer (Shift: the selection reaches it).
    // A drag from there selects, as on any text.
    bool press_in_editing_host(Tab& tab, dom::Element const& target, int x, int y, bool shift)
    {
        if (!tab.realm)
            return false;
        if (&target.document() != tab.document.get())
            return press_in_frame_editing_host(tab, target, x, y, shift);
        dom::Element* const host = tab.realm->editing_host(const_cast<dom::Element&>(target));
        if (!host)
            return false;
        bool const was_focused = tab.controls.focused == host;
        focus_control(tab, host, false);
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        // The runs of the host alone, so that a press in its padding lands
        // on its own text.
        std::vector<layout::TextRun const*> host_runs;
        std::vector<std::size_t> indexes;
        for (std::size_t i = 0; i < tab.runs.size(); ++i) {
            for (dom::Node const* at = tab.runs[i]->source; at; at = at->parent()) {
                if (at == host) {
                    host_runs.push_back(tab.runs[i]);
                    indexes.push_back(i);
                    break;
                }
            }
        }
        std::optional<std::pair<dom::Node*, std::uint32_t>> place;
        if (point && !host_runs.empty()) {
            if (std::optional<TextPosition> const local = position_at(host_runs, point->first, point->second))
                place = dom_point_of(tab.runs, TextPosition { indexes[local->run], local->offset });
        }
        if (!place)
            place = std::pair<dom::Node*, std::uint32_t> { host, 0 };
        std::optional<bindings::Realm::SelectionPoints> const now = tab.realm->selection();
        script_started = std::chrono::steady_clock::now();
        if (shift && was_focused && now)
            tab.realm->set_selection(*now->anchor, now->anchor_offset, *place->first, place->second);
        else
            tab.realm->set_selection(*place->first, place->second, *place->first, place->second);
        ensure_fresh(tab);
        tab.selection_seen = tab.realm->selection_version();
        tab.selection.reset();
        pull_selection(tab);
        // A drag goes on from here as a selection of the page's text does.
        TextPosition const start = tab.selection ? tab.selection->anchor : TextPosition {};
        if (std::optional<std::pair<float, float>> const at = page_point(x, y)) {
            if (std::optional<TextPosition> const p = position_at(tab.runs, at->first, at->second)) {
                tab.selection = Selection { shift && tab.selection ? start : *p, *p };
                editing_drag = true;
                selecting = true;
            }
        }
        // (A selection that is only a caret stays for the drag to extend;
        // the next look at the document's selection lets it go.)
        dirty.mark();
        return true;
    }

    // A press in an editor inside a frame: the frame's document takes the
    // caret where the frame's text is under the pointer.
    bool press_in_frame_editing_host(Tab& tab, dom::Element const& target, int x, int y, bool shift)
    {
        dom::Element const* const container = frame_holding_in(tab.frames, target.document());
        FrameView* const view = container ? view_of(tab, container) : nullptr;
        if (!view || !view->realm)
            return false;
        dom::Element* const host = view->realm->editing_host(const_cast<dom::Element&>(target));
        if (!host)
            return false;
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        std::vector<FrameStep> const chain = point ? frames_at(tab, point->first, point->second) : std::vector<FrameStep> {};
        if (chain.empty() || chain.back().view != view)
            return false;
        bool const was_focused = tab.controls.focused == host;
        focus_control(tab, host, false);
        std::vector<layout::TextRun const*> host_runs;
        std::vector<std::size_t> indexes;
        for (std::size_t i = 0; i < view->runs.size(); ++i) {
            for (dom::Node const* at = view->runs[i]->source; at; at = at->parent()) {
                if (at == host) {
                    host_runs.push_back(view->runs[i]);
                    indexes.push_back(i);
                    break;
                }
            }
        }
        std::optional<std::pair<dom::Node*, std::uint32_t>> place;
        if (!host_runs.empty()) {
            if (std::optional<TextPosition> const local = position_at(host_runs, chain.back().x, chain.back().y))
                place = dom_point_of(view->runs, TextPosition { indexes[local->run], local->offset });
        }
        if (!place)
            place = std::pair<dom::Node*, std::uint32_t> { host, 0 };
        std::optional<bindings::Realm::SelectionPoints> const now = view->realm->selection();
        script_started = std::chrono::steady_clock::now();
        if (shift && was_focused && now)
            view->realm->set_selection(*now->anchor, now->anchor_offset, *place->first, place->second);
        else
            view->realm->set_selection(*place->first, place->second, *place->first, place->second);
        ensure_fresh(tab);
        if (std::optional<EditingFocus> const editing = editing_focus(tab))
            pull_frame_selection(tab, *editing);
        // A drag goes on from here as a selection of the container's text does.
        if (FrameView const* const fresh = view_of(tab, container)) {
            std::optional<std::pair<float, float>> const again = page_point(x, y);
            std::vector<FrameStep> const steps = again ? frames_at(tab, again->first, again->second) : std::vector<FrameStep> {};
            if (!steps.empty() && steps.back().view == fresh) {
                if (std::optional<TextPosition> const p = position_at(fresh->runs, steps.back().x, steps.back().y)) {
                    TextPosition const start = shift && tab.selection ? tab.selection->anchor : *p;
                    tab.selection = Selection { start, *p };
                    tab.selection_frame = container;
                    tab.selection_view = shared_view_in(tab.frames, container);
                    editing_drag = true;
                    selecting = true;
                }
            }
        }
        dirty.mark();
        return true;
    }

    // Moves the caret (or with Shift the selection's focus) by a key, over
    // the page's text as it is laid out.
    bool move_in_editing_host(Tab& tab, EditingFocus const& editing, KeyEvent const& key)
    {
        std::optional<EditingSurface> const surface = surface_of(tab, editing.frame);
        if (!surface)
            return true;
        std::vector<layout::TextRun const*> const& runs = *surface->runs;
        std::optional<bindings::Realm::SelectionPoints> const points = editing.realm->selection();
        if (!points)
            return false;
        std::optional<TextPosition> const anchor = text_position_of(runs, *points->anchor, points->anchor_offset);
        std::optional<TextPosition> focus = text_position_of(runs, *points->focus, points->focus_offset);
        if (!focus || runs.empty())
            return true;
        bool const collapsed = points->anchor == points->focus && points->anchor_offset == points->focus_offset;
        std::optional<TextPosition> next;
        auto const word_step = [&](TextPosition at, int direction) {
            // Past the spaces, then the letters, as Ctrl with an arrow does.
            auto const char_at = [&](TextPosition p) -> std::optional<char32_t> {
                layout::TextRun const& run = *runs[p.run];
                if (direction > 0)
                    return p.offset < run.text.size() ? std::optional<char32_t>(run.text[p.offset]) : std::nullopt;
                return p.offset > 0 ? std::optional<char32_t>(run.text[p.offset - 1]) : std::nullopt;
            };
            auto const letter = [](char32_t c) { return c != U' ' && c != 0xA0 && c != U'\t' && !(c < 0x80 && std::ispunct(static_cast<int>(c))); };
            for (int guard = 0; guard < 4096; ++guard) {
                std::optional<char32_t> const c = char_at(at);
                if (c && letter(*c))
                    break;
                TextPosition const moved = step(tab, at, direction);
                if (moved == at)
                    return at;
                at = moved;
            }
            for (int guard = 0; guard < 4096; ++guard) {
                std::optional<char32_t> const c = char_at(at);
                if (!c || !letter(*c))
                    break;
                TextPosition const moved = step(tab, at, direction);
                if (moved == at)
                    break;
                at = moved;
            }
            return at;
        };
        switch (key.key) {
        case Key::Left:
        case Key::Right: {
            int const direction = key.key == Key::Left ? -1 : +1;
            if (!collapsed && !key.shift && anchor) {
                // A selection collapses to its side first.
                bool const focus_first = *focus < *anchor;
                next = (direction < 0) == focus_first ? *focus : *anchor;
            } else {
                next = key.ctrl ? word_step(*focus, direction) : step(tab, *focus, direction);
            }
            break;
        }
        case Key::Up: next = line_step(tab, *focus, -1); break;
        case Key::Down: next = line_step(tab, *focus, +1); break;
        case Key::Home: next = key.ctrl ? TextPosition { 0, 0 } : line_end(tab, *focus, false); break;
        case Key::End: next = key.ctrl ? TextPosition { runs.size() - 1, runs.back()->text.size() } : line_end(tab, *focus, true); break;
        default: return false;
        }
        if (!next)
            return true;
        std::optional<std::pair<dom::Node*, std::uint32_t>> const place = dom_point_of(runs, *next);
        if (!place)
            return true;
        // The caret stays in its host.
        bool inside = false;
        for (dom::Node const* at = place->first; at; at = at->parent()) {
            if (at == editing.host) {
                inside = true;
                break;
            }
        }
        if (!inside)
            return true;
        script_started = std::chrono::steady_clock::now();
        if (key.shift)
            editing.realm->set_selection(*points->anchor, points->anchor_offset, *place->first, place->second);
        else
            editing.realm->set_selection(*place->first, place->second, *place->first, place->second);
        pull_selection(tab);
        reveal_caret(tab, editing);
        dirty.mark();
        return true;
    }

    // The caret kept in sight as it moves: every box that scrolls around it
    // — the editor's own, when it is one — and then the page, moved the
    // least that shows it, as every browser does while one types.
    void reveal_caret(Tab& tab, EditingFocus const& editing)
    {
        std::optional<bindings::Realm::SelectionPoints> const points = editing.realm->selection();
        if (!points)
            return;
        if (editing.frame) {
            // An editor in a frame: the page brought to where the caret is.
            std::optional<EditingSurface> const surface = surface_of(tab, editing.frame);
            std::optional<CaretBox> const box = surface ? caret_box(*surface, *points->focus, points->focus_offset) : std::nullopt;
            if (!box || !reader_scrolls(tab.layout))
                return;
            int const top = static_cast<int>(surface->y + box->top);
            int const bottom = static_cast<int>(surface->y + box->top + box->height) + 1;
            ChromeLayout const c = layout_chrome();
            int const margin = std::min(c.content.height / 8, bottom - top);
            if (top < tab.scroll_y)
                set_scroll(tab, top - margin);
            else if (bottom > tab.scroll_y + c.content.height)
                set_scroll(tab, bottom - c.content.height + margin);
            return;
        }
        auto const caret_rect = [&]() -> std::optional<Rect> {
            std::optional<CaretBox> const box = caret_box(tab, *points->focus, points->focus_offset);
            if (!box)
                return std::nullopt;
            return Rect { static_cast<int>(box->x), static_cast<int>(box->top), 1, static_cast<int>(box->height) + 1 };
        };
        if (!caret_rect())
            return;
        if (layout::Fragment const* const host_box = fragment_for(tab.layout.root, editing.host)) {
            std::vector<layout::Fragment const*> chain;
            if (scroll_chain(tab.layout.root, host_box, nullptr, chain)) {
                if (layout::is_scroll_container(*host_box))
                    chain.push_back(host_box);
                if (!chain.empty()) {
                    reveal_within_boxes(tab, chain, [&] { return caret_rect().value_or(Rect {}); });
                    ensure_fresh(tab);
                }
            }
        }
        std::optional<Rect> const at = caret_rect();
        if (!at || !reader_scrolls(tab.layout))
            return;
        ChromeLayout const c = layout_chrome();
        int const margin = std::min(c.content.height / 8, static_cast<int>(at->height));
        if (at->y < tab.scroll_y)
            set_scroll(tab, at->y - margin);
        else if (at->bottom() > tab.scroll_y + c.content.height)
            set_scroll(tab, at->bottom() - c.content.height + margin);
    }

    // An edit made and shown: the page's listeners have run, its layout is
    // made again, the selection drawn from the document's and the caret
    // brought into sight.
    void edited(Tab& tab)
    {
        ensure_fresh(tab);
        tab.selection.reset();
        pull_selection(tab);
        if (std::optional<EditingFocus> const editing = editing_focus(tab))
            reveal_caret(tab, *editing);
        dirty.mark();
    }

    // --- Drag and drop (HTML §6.11.5) -------------------------------------------------

    // What a press at a window point would drag, if anything.
    std::optional<DragCandidate> drag_candidate_at(Tab& tab, int x, int y)
    {
        std::optional<PageHit> const hit = page_hit(x, y);
        if (!hit || !hit->realm || !hit->element)
            return std::nullopt;
        DragCandidate candidate;
        candidate.realm = hit->realm;
        candidate.x = x;
        candidate.y = y;
        candidate.init = hit->init;
        candidate.init.buttons = 1;
        // In a focused field's selected text: that text (a password's never
        // leaves its field).
        if (dom::Element const* const control = tab.controls.focused;
            control && layout::is_text_kind(layout::control_kind(*control)) && layout::control_kind(*control) != layout::ControlKind::Password
            && control_at(x, y) == control && on_field_selection(tab, *control, x, y)) {
            dom::forms::TextSelection const selection = field_selection(tab, *control);
            std::u32string const text = field_text(tab, *control);
            std::string const part = utf8_of(text.substr(selection.start, selection.end - selection.start));
            candidate.kind = "selection";
            candidate.source = const_cast<dom::Element*>(control);
            candidate.data.emplace_back("text/plain", part);
            candidate.label = part;
            candidate.field = control;
            candidate.field_range = { selection.start, selection.end };
            return candidate;
        }
        // In the selection: the selected text and its markup.
        if (tab.selection && !(tab.selection->anchor == tab.selection->focus)) {
            std::optional<std::pair<float, float>> const point = page_point(x, y);
            std::vector<layout::TextRun const*> const& runs = runs_of(tab);
            float px = point ? point->first : 0;
            float py = point ? point->second : 0;
            bool inside_frame = true;
            if (tab.selection_frame) {
                std::vector<FrameStep> const chain = frames_to(tab, tab.selection_frame);
                inside_frame = !chain.empty() && hit->view == chain.back().view;
                if (!chain.empty()) {
                    auto const [ox, oy] = origin_of(chain);
                    px -= ox;
                    py -= oy;
                }
            } else {
                inside_frame = hit->view == nullptr;
            }
            auto const [from, to] = ordered(*tab.selection);
            std::optional<TextPosition> const at = point && inside_frame ? position_at(runs, px, py) : std::nullopt;
            // The letter under the pointer, not the caret place nearest it:
            // a press on the selection's last letter is in the selection.
            std::optional<TextPosition> letter = at;
            if (letter && letter->run < runs.size() && letter->offset > 0
                && runs[letter->run]->x + prefix_width(*runs[letter->run], letter->offset) > px)
                --letter->offset;
            bool const within = letter && !(*letter < from) && *letter < to && run_contains(runs, *letter, px, py);
            if (within) {
                std::string const text = selected_text(tab);
                push_selection(tab);
                candidate.kind = "selection";
                candidate.source = hit->element;
                candidate.data.emplace_back("text/plain", text);
                if (std::string const markup = hit->realm->selection_markup(); !markup.empty())
                    candidate.data.emplace_back("text/html", markup);
                candidate.label = text;
                candidate.dragged = hit->realm->selection();
                return candidate;
            }
        }
        // An element made draggable, a link, a picture — draggable="false"
        // on the way up keeps any of them still.
        for (dom::Node* at = hit->element; at && at->is_element(); at = at->parent()) {
            auto* const element = static_cast<dom::Element*>(at);
            if (dom::Attr const* const draggable = element->find_attribute("draggable")) {
                if (draggable->value == "false")
                    return std::nullopt;
                if (draggable->value == "true") {
                    candidate.kind = "element";
                    candidate.source = element;
                    candidate.label = html::text_content(*element).substr(0, 60);
                    return candidate;
                }
            }
            if (element->is_html("a") && element->has_attribute("href")) {
                std::optional<net::Url> const url = link_at(x, y);
                if (!url)
                    return std::nullopt;
                std::string const link_address = url->serialize();
                std::string text = html::text_content(*element);
                candidate.kind = "link";
                candidate.source = element;
                candidate.data.emplace_back("text/uri-list", link_address);
                candidate.data.emplace_back("text/plain", link_address);
                candidate.data.emplace_back("text/html", "<a href=\"" + link_address + "\">" + (text.empty() ? link_address : text) + "</a>");
                candidate.label = text.empty() ? link_address : text;
                return candidate;
            }
            if (element->is_html("img") && element->has_attribute("src")) {
                candidate.kind = "element";
                candidate.source = element;
                std::string const src = element->find_attribute("src")->value;
                candidate.data.emplace_back("text/uri-list", src);
                candidate.data.emplace_back("text/html", "<img src=\"" + src + "\">");
                candidate.label = src;
                return candidate;
            }
        }
        return std::nullopt;
    }

    // A document's body element, if it has one.
    static dom::Element* body_of(dom::Document& document)
    {
        for (dom::Node* html : document.children()) {
            if (!html->is_element() || !static_cast<dom::Element*>(html)->is_html("html"))
                continue;
            for (dom::Node* child : html->children()) {
                if (child->is_element() && static_cast<dom::Element*>(child)->is_html("body"))
                    return static_cast<dom::Element*>(child);
            }
        }
        return nullptr;
    }

    // Whether a position found under a point is on that run's own line (a
    // point past a line's end finds the end, which is no press "in" it).
    static bool run_contains(std::vector<layout::TextRun const*> const& runs, TextPosition at, float x, float y)
    {
        if (at.run >= runs.size())
            return false;
        layout::TextRun const& run = *runs[at.run];
        text::FaceMetrics const metrics = run_metrics(run);
        float const right = run.x + prefix_width(run, run.text.size());
        return y >= run.baseline_y - metrics.ascent && y <= run.baseline_y + metrics.descent && x >= run.x && x <= right;
    }

    // The press became a drag: dragstart, and the press itself is over.
    bool begin_drag()
    {
        DragCandidate candidate = std::move(*drag_candidate);
        drag_candidate.reset();
        Tab* const tab = active_tab();
        if (!tab || !candidate.realm || !candidate.source || !candidate.source->is_connected() || !realm_alive(*tab, candidate.realm))
            return false;
        script_started = std::chrono::steady_clock::now();
        if (!candidate.realm->drag_start(*candidate.source, candidate.init, candidate.data, candidate.kind)) {
            ensure_fresh(*tab);
            dirty.mark();
            return false;
        }
        // A drag under way: the press is over for the page (pointercancel,
        // and no mouseup or click to come), and no text is selected by it.
        candidate.realm->pointer_cancelled(candidate.init);
        pressed_realm = nullptr;
        selecting = false;
        editing_drag = false;
        if (candidate.kind != "selection")
            clear_selection(*tab);
        field_drag.reset();
        DragOperation operation;
        operation.realm = candidate.realm;
        operation.label = candidate.label;
        operation.dragged = candidate.dragged;
        operation.from_selection = candidate.kind == "selection";
        operation.init = candidate.init;
        operation.field = candidate.field;
        operation.field_range = candidate.field_range;
        drag_op = std::move(operation);
        ensure_fresh(*tab);
        dirty.mark();
        return true;
    }

    // The pointer moved with something dragged (HTML §6.11.5's "drag-and-
    // drop processing model" steps for a move): drag at the source, then
    // dragenter and dragleave as the element under the pointer changes,
    // then dragover, which decides what a drop here would do.
    void drag_moved(int x, int y)
    {
        Tab* const tab = active_tab();
        DragOperation& op = *drag_op;
        bindings::Realm* const realm = op.realm;
        if (!tab || !realm_alive(*tab, realm) || !realm->dragging()) {
            drag_op.reset();
            return;
        }
        script_started = std::chrono::steady_clock::now();
        std::optional<PageHit> const hit = hover == Hover::Content ? page_hit(x, y) : std::nullopt;
        bindings::MouseInit init = hit ? hit->init : op.init;
        init.buttons = 1;
        op.init = init;
        dom::Element* const source = realm->drag_source();
        if (source && source->is_connected() && !realm->drag_event(*source, "drag", init)) {
            cancel_drag();
            return;
        }
        dom::Element* const immediate = hit && hit->realm == realm ? hit->element : nullptr;
        if (immediate != op.immediate) {
            op.immediate = immediate;
            dom::Element* next = nullptr;
            if (immediate) {
                bool const taken = !realm->drag_event(*immediate, "dragenter", init);
                if (taken || realm->editing_host(*immediate) || droppable_field(*immediate))
                    next = immediate;
                else if (dom::Element* const body = body_of(immediate->document())) {
                    if (body != op.current)
                        realm->drag_event(*body, "dragenter", init);
                    next = body;
                }
            }
            if (op.current && op.current != next && op.current->is_connected()) {
                bindings::MouseInit left = init;
                left.related_target = next;
                realm->drag_event(*op.current, "dragleave", left);
            }
            op.current = next;
        }
        op.operation = "none";
        op.drop_host = nullptr;
        op.drop_point.reset();
        op.drop_field = nullptr;
        if (op.current && op.current->is_connected()) {
            bool const taken = !realm->drag_event(*op.current, "dragover", init);
            std::string const allowed = realm->drag_effect_allowed();
            auto const allows = [&](std::string const& effect) {
                return allowed == "uninitialized" || allowed == "all" || allowed == effect || (allowed == "copyLink" && (effect == "copy" || effect == "link"))
                    || (allowed == "copyMove" && (effect == "copy" || effect == "move")) || (allowed == "linkMove" && (effect == "link" || effect == "move"));
            };
            if (taken) {
                std::string const effect = realm->drag_drop_effect();
                op.operation = effect != "none" && allows(effect) ? effect : "none";
            } else if (op.external && !op.files.empty()) {
                // Files from another program: a file input takes them; anywhere
                // else a drop opens the first in the tab, as every engine does.
                op.operation = "copy";
                if (hit && hit->realm == realm && hit->element && layout::is_control(*hit->element)
                    && layout::control_kind(*hit->element) == layout::ControlKind::File && !dom::forms::actually_disabled(*hit->element))
                    op.drop_file_input = hit->element;
                else
                    op.drop_file_input = nullptr;
            } else if (dom::Element const* const field = hit && hit->realm == realm ? droppable_field(*op.current) : nullptr) {
                // A text field takes text by default, as an editor does: moved
                // when it is a selection's from this document, else copied.
                bool has_text = false;
                for (auto const& [format, value] : realm->drag_data())
                    has_text = has_text || format == "text/plain";
                if (has_text) {
                    std::string const wanted = op.from_selection && allows("move") ? "move" : "copy";
                    op.operation = allows(wanted) ? wanted : allows("copy") ? "copy" : "none";
                    if (op.operation != "none") {
                        op.drop_field = field;
                        op.drop_index = field_index_at(*tab, *field, x, y).value_or(field_text(*tab, *field).size());
                        // Not into the dragged text itself.
                        if (op.field == field && op.drop_index > op.field_range.first && op.drop_index < op.field_range.second)
                            op.operation = "none", op.drop_field = nullptr;
                    }
                }
            } else if (dom::Element* const host = hit && hit->realm == realm ? realm->editing_host(*op.current) : nullptr) {
                // An editor takes text by default: moved within the
                // document it came from, copied otherwise.
                bool has_text = false;
                for (auto const& [format, value] : realm->drag_data())
                    has_text = has_text || format == "text/plain" || format == "text/html" || format == "text/uri-list";
                if (has_text) {
                    std::string const wanted = op.from_selection && allows("move") ? "move" : "copy";
                    op.operation = allows(wanted) ? wanted : allows("copy") ? "copy" : "none";
                    if (op.operation != "none") {
                        op.drop_host = host;
                        op.drop_point = drop_point_at(*tab, *host, hit->view, x, y);
                    }
                }
            }
        }
        dirty.mark();
    }

    // Where in an editing host a drop at a window point puts its text.
    std::optional<std::pair<dom::Node*, std::uint32_t>> drop_point_at(Tab& tab, dom::Element& host, FrameView* view, int x, int y)
    {
        std::optional<std::pair<float, float>> point = page_point(x, y);
        if (!point)
            return std::nullopt;
        std::vector<layout::TextRun const*> const* runs = &tab.runs;
        if (view) {
            std::vector<FrameStep> const chain = frames_at(tab, point->first, point->second);
            if (chain.empty() || chain.back().view != view)
                return std::nullopt;
            point = std::pair { chain.back().x, chain.back().y };
            runs = &view->runs;
        }
        std::vector<layout::TextRun const*> host_runs;
        std::vector<std::size_t> indexes;
        for (std::size_t i = 0; i < runs->size(); ++i) {
            for (dom::Node const* at = (*runs)[i]->source; at; at = at->parent()) {
                if (at == &host) {
                    host_runs.push_back((*runs)[i]);
                    indexes.push_back(i);
                    break;
                }
            }
        }
        if (host_runs.empty())
            return std::pair<dom::Node*, std::uint32_t> { &host, static_cast<std::uint32_t>(host.children().size()) };
        std::optional<TextPosition> const local = position_at(host_runs, point->first, point->second);
        if (!local)
            return std::nullopt;
        return dom_point_of(*runs, TextPosition { indexes[local->run], local->offset });
    }

    // --- Drags from other programs -------------------------------------------------

    // The files a text/uri-list names that are on this machine (RFC 2483:
    // a line each, # lines comments).
    static std::vector<dom::forms::ChosenFile> files_of_uri_list(std::string const& list)
    {
        std::vector<dom::forms::ChosenFile> files;
        std::size_t start = 0;
        while (start < list.size()) {
            std::size_t end = list.find('\n', start);
            if (end == std::string::npos)
                end = list.size();
            std::string line = list.substr(start, end - start);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                line.pop_back();
            start = end + 1;
            if (line.empty() || line[0] == '#')
                continue;
            if (std::optional<std::string> const path = platform::path_of_file_uri(line)) {
                std::error_code error;
                if (std::filesystem::is_regular_file(*path, error))
                    files.push_back(chosen_file(*path));
            }
        }
        return files;
    }

    // The shell: a drag from another program enters the window. What it
    // offers is named as pages know formats (text, markup, links), its files
    // read from its list of them now, so the page sees "Files" as it moves.
    void os_drag_enter(int x, int y, std::vector<std::string> const& offered, Browser::DragReader read, Browser::DragAnswer answer)
    {
        // Our own drag, out on the desktop, passing back over the window:
        // not a drag from another program (the page that began it is waiting
        // for its end).
        if (drag_out_open) {
            if (answer)
                answer(platform::Window::DragAction::None, {});
            return;
        }
        OsDrag drag;
        drag.read = std::move(read);
        drag.answer = std::move(answer);
        auto const offers = [&](std::string_view format) { return std::find(offered.begin(), offered.end(), format) != offered.end(); };
        for (char const* text : { "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING" }) {
            if (offers(text)) {
                drag.formats.emplace_back("text/plain", text);
                break;
            }
        }
        if (offers("text/html"))
            drag.formats.emplace_back("text/html", "text/html");
        if (offers("text/uri-list")) {
            std::optional<std::string> const list = drag.read ? drag.read("text/uri-list") : std::nullopt;
            if (list)
                drag.files = files_of_uri_list(*list);
            if (drag.files.empty())
                drag.formats.emplace_back("text/uri-list", "text/uri-list");
        }
        // A drag of files is files alone, as the engines show it.
        if (!drag.files.empty())
            drag.formats.clear();
        std::vector<std::string> names;
        for (auto const& [name, offer] : drag.formats)
            names.push_back(name);
        std::vector<dom::forms::ChosenFile> files = drag.files;
        os_drag = std::move(drag);
        if (pages_in_engines) {
            auto const [px, py] = to_page(x, y);
            ask_front([px, py, names, files](Browser& page) { page.m_impl->page_drag_enter(px, py, names, files); });
            return;
        }
        page_drag_enter(x, y, names, files);
    }

    // The page: the drag begins here (no dragstart: its source is not here).
    void page_drag_enter(int x, int y, std::vector<std::string> const& formats, std::vector<dom::forms::ChosenFile> const& files)
    {
        Tab* const tab = active_tab();
        if (!tab || !tab->document || drag_op)
            return;
        update_hover(x, y);
        std::optional<PageHit> const hit = page_hit(x, y);
        bindings::Realm* const realm = hit && hit->realm ? hit->realm : tab->realm.get();
        if (!realm)
            return;
        script_started = std::chrono::steady_clock::now();
        realm->external_drag_start(formats, files);
        DragOperation operation;
        operation.realm = realm;
        operation.external = true;
        operation.files = files;
        if (hit)
            operation.init = hit->init;
        drag_op = std::move(operation);
        drag_moved(x, y);
        tell_drag_answer();
    }

    void page_drag_move(int x, int y)
    {
        if (!drag_op || !drag_op->external)
            return;
        update_hover(x, y);
        drag_moved(x, y);
        tell_drag_answer();
    }

    void page_drag_leave()
    {
        if (!drag_op || !drag_op->external)
            return;
        cancel_drag();
    }

    // The page's answer to what a drop here would do, to the shell's window
    // (through the shell when this is an engine).
    void tell_drag_answer()
    {
        std::string const operation = drag_op ? drag_op->operation : std::string("none");
        if (engine_self) {
            ask_shell([operation](Impl& shell, std::size_t) { shell.os_drag_answer(operation); });
            return;
        }
        os_drag_answer(operation);
    }

    void os_drag_answer(std::string const& operation)
    {
        if (!os_drag || !os_drag->answer || os_drag->answered == operation)
            return;
        os_drag->answered = operation;
        using Action = platform::Window::DragAction;
        Action const action = operation == "move" ? Action::Move : operation == "copy" ? Action::Copy : operation == "link" ? Action::Link : Action::None;
        std::string const format = !os_drag->files.empty() ? std::string("text/uri-list") : os_drag->formats.empty() ? std::string() : os_drag->formats.front().second;
        os_drag->answer(action, format);
    }

    // The shell: the drop. What the drag carries is read from its program
    // now, given to the page, and the page drops it.
    bool os_drag_drop(int x, int y)
    {
        if (!os_drag)
            return false;
        OsDrag drag = std::move(*os_drag);
        os_drag.reset();
        std::vector<std::pair<std::string, std::string>> data;
        if (drag.read) {
            for (auto const& [name, offer] : drag.formats) {
                if (std::optional<std::string> value = drag.read(offer))
                    data.emplace_back(name, std::move(*value));
            }
        }
        if (pages_in_engines) {
            auto const [px, py] = to_page(x, y);
            bool taken = false;
            ask_front([px, py, data, &taken](Browser& page) { taken = page.m_impl->page_drag_drop(px, py, data); });
            return taken || drag.answered != "none";
        }
        return page_drag_drop(x, y, std::move(data));
    }

    bool page_drag_drop(int x, int y, std::vector<std::pair<std::string, std::string>> data)
    {
        if (!drag_op || !drag_op->external)
            return false;
        page_drag_move(x, y);
        if (!drag_op)
            return false;
        Tab* const tab = active_tab();
        if (tab && realm_alive(*tab, drag_op->realm))
            drag_op->realm->external_drag_data(std::move(data));
        finish_drag();
        if (!dropped_file_to_open.empty()) {
            std::string const path = std::exchange(dropped_file_to_open, std::string());
            if (std::optional<net::Url> const url = net::parse_url("file://" + percent_encode_path(path)))
                open(*url);
        }
        return last_drop_operation != "none";
    }

    // A path as a file: URL's path, every byte that is not unreserved or a
    // slash written %XX.
    static std::string percent_encode_path(std::string const& path)
    {
        std::string out;
        for (unsigned char const c : path) {
            if (std::isalnum(c) || c == '/' || c == '-' || c == '.' || c == '_' || c == '~')
                out += static_cast<char>(c);
            else {
                char buffer[4];
                std::snprintf(buffer, sizeof buffer, "%%%02X", c);
                out += buffer;
            }
        }
        return out;
    }

    void os_drag_leave()
    {
        os_drag.reset();
        if (pages_in_engines) {
            ask_front([](Browser& page) { page.m_impl->page_drag_leave(); });
            return;
        }
        page_drag_leave();
    }

    void os_drag_move(int x, int y)
    {
        if (!os_drag)
            return;
        if (pages_in_engines) {
            auto const [px, py] = to_page(x, y);
            ask_front([px, py](Browser& page) { page.m_impl->page_drag_move(px, py); });
            return;
        }
        page_drag_move(x, y);
    }

    std::string dropped_file_to_open;
    std::string last_drop_operation;

    // A text field a drop may go into: one that can be typed in.
    static dom::Element const* droppable_field(dom::Element const& element)
    {
        if (!layout::is_control(element) || !layout::is_text_kind(layout::control_kind(element)) || element.has_attribute("disabled")
            || element.has_attribute("readonly"))
            return nullptr;
        return &element;
    }

    // A drop into a text field (HTML §6.11.5's default action, Input Events):
    // when the text moves, it leaves its place first (deleteByDrag, in the
    // field or the editor it came from), then it goes in at the drop point
    // (insertFromDrop), selected, with the focus.
    void drop_into_field(Tab& tab, DragOperation const& op, std::vector<std::pair<std::string, std::string>> const& data, bool move)
    {
        std::string text;
        for (auto const& [format, value] : data) {
            if (format == "text/plain") {
                text = value;
                break;
            }
        }
        if (text.empty())
            return;
        dom::Element const& field = *op.drop_field;
        std::size_t at = op.drop_index;
        if (move && op.field && op.field->is_connected()) {
            if (field_edit(tab, *op.field, "deleteByDrag", op.field_range.first, op.field_range.second, {}) && op.field == &field
                && at >= op.field_range.second)
                at -= op.field_range.second - op.field_range.first;
        } else if (move && op.dragged && op.realm && op.dragged->anchor && op.dragged->focus) {
            op.realm->set_selection(*op.dragged->anchor, op.dragged->anchor_offset, *op.dragged->focus, op.dragged->focus_offset);
            op.realm->edit("deleteByDrag");
        }
        focus_control(tab, &field, false);
        dom::forms::TextSelection drop_at;
        drop_at.start = drop_at.end = at;
        state_of(tab, field).selection = drop_at;
        std::u32string inserted = decode_utf8(text);
        if (layout::control_kind(field) != layout::ControlKind::TextArea)
            std::replace_if(inserted.begin(), inserted.end(), [](char32_t c) { return c == U'\n' || c == U'\r'; }, U' ');
        field_edit(tab, field, "insertFromDrop", at, at, std::move(inserted), true);
    }

    // The button came up with something dragged: drop where the drag
    // stands (the page's, else into an editor by default), then dragend.
    void finish_drag()
    {
        DragOperation op = std::move(*drag_op);
        drag_op.reset();
        Tab* const tab = active_tab();
        bindings::Realm* const realm = op.realm;
        if (!tab || !realm_alive(*tab, realm) || !realm->dragging())
            return;
        script_started = std::chrono::steady_clock::now();
        std::string operation = op.operation;
        if (op.current && op.current->is_connected() && operation != "none") {
            std::vector<std::pair<std::string, std::string>> const data = realm->drag_data();
            if (!realm->drag_event(*op.current, "drop", op.init, operation)) {
                // The page took the drop as its own; what it said it did stands.
                std::string const effect = realm->drag_drop_effect();
                operation = effect;
            } else if (op.external && !op.files.empty()) {
                if (op.drop_file_input && op.drop_file_input->is_connected()) {
                    std::vector<std::string> paths;
                    for (dom::forms::ChosenFile const& file : op.files)
                        paths.push_back(file.path);
                    if (!op.drop_file_input->has_attribute("multiple") && paths.size() > 1)
                        paths.resize(1);
                    files_chosen(op.drop_file_input, paths);
                } else {
                    dropped_file_to_open = op.files.front().path;
                }
            } else if (op.drop_field && op.drop_field->is_connected()) {
                drop_into_field(*tab, op, data, operation == "move" && op.from_selection);
            } else if (op.drop_host && op.drop_point && op.drop_point->first->is_connected()) {
                // Into the editor: the caret at the drop point, the text in
                // (the dragged selection out of its place first, when moved).
                focus_control(*tab, op.drop_host, false);
                realm->set_selection(*op.drop_point->first, op.drop_point->second, *op.drop_point->first, op.drop_point->second);
                realm->drop_into_editing_host(data, operation == "move" && op.from_selection, op.dragged);
            } else {
                operation = "none";
            }
        } else if (op.current && op.current->is_connected()) {
            realm->drag_event(*op.current, "dragleave", op.init);
        }
        if (dom::Element* const source = realm->drag_source(); source && source->is_connected())
            realm->drag_event(*source, "dragend", op.init, operation);
        realm->drag_finished();
        last_drop_operation = operation;
        if (std::optional<EditingFocus> const editing = editing_focus(*tab))
            edited(*tab);
        else
            ensure_fresh(*tab);
        dirty.mark();
    }

    // The page's drag has left the window: dragleave where it stood, and it
    // is the desktop's from here (its formats from the drag data store, its
    // effects from effectAllowed), until drag_out_finished.
    void drag_left_window()
    {
        if (!drag_op || drag_op->external)
            return;
        DragOperation op = std::move(*drag_op);
        drag_op.reset();
        Tab* const tab = active_tab();
        bindings::Realm* const realm = op.realm;
        if (!tab || !realm_alive(*tab, realm) || !realm->dragging())
            return;
        script_started = std::chrono::steady_clock::now();
        if (op.current && op.current->is_connected())
            realm->drag_event(*op.current, "dragleave", op.init);
        platform::Window::DragOut out;
        out.data = realm->drag_data();
        std::string const allowed = realm->drag_effect_allowed();
        bool const editable_source = op.field != nullptr || (op.from_selection && op.dragged && op.dragged->anchor
            && realm->editing_host(*op.dragged->anchor) != nullptr);
        out.copy = allowed == "uninitialized" || allowed == "all" || allowed.starts_with("copy");
        out.move = allowed == "move" || allowed == "all" || allowed == "copyMove" || allowed == "linkMove"
            || (allowed == "uninitialized" && editable_source);
        out_drag = OutDrag { realm, op.init, op.field, op.field_range, op.dragged, op.from_selection };
        ensure_fresh(*tab);
        dirty.mark();
        if (engine_self)
            ask_shell([out](Impl& shell, std::size_t) { shell.start_drag_out(out); });
        else
            start_drag_out(out);
    }

    // The shell hands it to the window; a window that cannot take it ends it
    // at once, with nothing done.
    void start_drag_out(platform::Window::DragOut const& out)
    {
        if (drag_out_starter && !out.data.empty() && drag_out_starter(out)) {
            drag_out_open = true;
            return;
        }
        drag_out_ended("none");
    }

    // The desktop's word on it (DragOutEnded): told to the page whose drag
    // it was.
    void drag_out_ended(std::string const& effect)
    {
        drag_out_open = false;
        if (pages_in_engines) {
            ask_front([effect](Browser& page) { page.m_impl->drag_out_finished(effect); });
            return;
        }
        drag_out_finished(effect);
    }

    // The source's dragend with what was done; a move takes the text out of
    // the field or the editor it came from (deleteByDrag), as a drop in the
    // page would.
    void drag_out_finished(std::string const& effect)
    {
        if (!out_drag)
            return;
        OutDrag out = std::move(*out_drag);
        out_drag.reset();
        Tab* const tab = active_tab();
        bindings::Realm* const realm = out.realm;
        if (!tab || !realm_alive(*tab, realm) || !realm->dragging())
            return;
        script_started = std::chrono::steady_clock::now();
        if (effect == "move") {
            if (out.field && out.field->is_connected()) {
                field_edit(*tab, *out.field, "deleteByDrag", out.field_range.first, out.field_range.second, {});
            } else if (out.from_selection && out.dragged && out.dragged->anchor && out.dragged->focus
                && out.dragged->anchor->is_connected() && out.dragged->focus->is_connected()) {
                realm->set_selection(*out.dragged->anchor, out.dragged->anchor_offset, *out.dragged->focus, out.dragged->focus_offset);
                realm->edit("deleteByDrag");
            }
        }
        if (dom::Element* const source = realm->drag_source(); source && source->is_connected())
            realm->drag_event(*source, "dragend", out.init, effect);
        realm->drag_finished();
        last_drop_operation = effect;
        if (std::optional<EditingFocus> const editing = editing_focus(*tab))
            edited(*tab);
        else
            ensure_fresh(*tab);
        dirty.mark();
    }

    // Escape, or the page's drag event cancelled: dragleave where the drag
    // stood, and dragend with nothing done.
    void cancel_drag()
    {
        DragOperation op = std::move(*drag_op);
        drag_op.reset();
        Tab* const tab = active_tab();
        bindings::Realm* const realm = op.realm;
        if (!tab || !realm_alive(*tab, realm) || !realm->dragging())
            return;
        script_started = std::chrono::steady_clock::now();
        if (op.current && op.current->is_connected())
            realm->drag_event(*op.current, "dragleave", op.init);
        if (dom::Element* const source = realm->drag_source(); source && source->is_connected())
            realm->drag_event(*source, "dragend", op.init, "none");
        realm->drag_finished();
        ensure_fresh(*tab);
        dirty.mark();
    }

    // A key while an editing host has the focus; true when it took it.
    bool editing_key(Tab& tab, KeyEvent const& key)
    {
        std::optional<EditingFocus> const editing = editing_focus(tab);
        if (!editing || key.alt)
            return false;
        bindings::Realm& realm = *editing->realm;
        auto const run_edit = [&](std::string_view input_type, std::string const& data = {}) {
            script_started = std::chrono::steady_clock::now();
            realm.edit(input_type, data);
            edited(tab);
            return true;
        };
        if (key.ctrl && key.key == Key::Letter) {
            switch (key.letter) {
            case U'A': {
                script_started = std::chrono::steady_clock::now();
                realm.set_selection(*editing->host, 0, *editing->host, static_cast<std::uint32_t>(editing->host->children().size()));
                pull_selection(tab);
                dirty.mark();
                return true;
            }
            case U'B': return run_edit("formatBold");
            case U'I': return run_edit("formatItalic");
            case U'Z': return run_edit(key.shift ? "historyRedo" : "historyUndo");
            case U'Y': return run_edit("historyRedo");
            case U'X': {
                if (page_took_clipboard(tab, "cut"))
                    return true;
                platform::ClipboardContent const content = page_selection_content(tab);
                if (content.text.empty())
                    return true;
                write_clipboard_content(content);
                return run_edit("deleteByCut");
            }
            case U'V': {
                // In an engine of its own thread with nothing told (its menu's
                // Paste): the shell reads, and sends the key back with it.
                if (engine_self && engine_self->threaded && !clipboard_fresh) {
                    ask_shell([key](Impl& shell, std::size_t at) { shell.key_into_page(at, key); });
                    return true;
                }
                std::optional<platform::ClipboardContent> const content = read_clipboard_content();
                clipboard_fresh = false;
                if (!content || (content->text.empty() && content->html.empty() && content->png.empty()))
                    return true;
                if (page_took_clipboard(tab, "paste", &*content))
                    return true;
                script_started = std::chrono::steady_clock::now();
                // Ctrl+Shift+V pastes the text alone, as in every browser.
                realm.paste_into_editing_host({ content->text, key.shift ? std::string() : content->html });
                edited(tab);
                return true;
            }
            default: return false;
            }
        }
        switch (key.key) {
        case Key::Backspace: return run_edit(key.ctrl ? "deleteWordBackward" : "deleteContentBackward");
        case Key::Delete: return run_edit(key.ctrl ? "deleteWordForward" : "deleteContentForward");
        case Key::Enter: return run_edit(key.shift ? "insertLineBreak" : "insertParagraph");
        case Key::Left:
        case Key::Right:
        case Key::Up:
        case Key::Down:
        case Key::Home:
        case Key::End: return move_in_editing_host(tab, *editing, key);
        // A letter, a digit or a space arrives as text (type_into_editing_host);
        // its key is kept from the page's own handling — link hints, scrolling.
        case Key::Space:
        case Key::Letter:
        case Key::Escape: return true;
        default: return false;
        }
    }

    // A character typed while an editing host has the focus.
    bool type_into_editing_host(char32_t code_point)
    {
        Tab* const tab = active_tab();
        std::optional<EditingFocus> const editing = tab ? editing_focus(*tab) : std::nullopt;
        if (!editing)
            return false;
        std::string utf8;
        append_utf8(utf8, code_point);
        script_started = std::chrono::steady_clock::now();
        editing->realm->edit("insertText", utf8);
        edited(*tab);
        return true;
    }

    void copy_selection()
    {
        if (address_focus) {
            if (!address.empty())
                platform::write_clipboard_text(address);
            return;
        }
        if (pages_in_engines) {
            ask_front([](Browser& shell) { shell.m_impl->copy_selection(); });
            return;
        }
        // A field's own selection; with the focus on a button or a checkbox
        // it is the page's that is copied.
        if (Tab* const with_control = tab_with_focused_control(); with_control && !editing_focus(*with_control)
            && layout::is_text_kind(layout::control_kind(*with_control->controls.focused))) {
            if (page_took_clipboard(*with_control, "copy"))
                return;
            if (std::optional<std::string> const value = selected_in_control(*with_control); value && !value->empty())
                write_clipboard(*value);
            return;
        }
        Tab* const tab = active_tab();
        if (!tab)
            return;
        if (page_took_clipboard(*tab, "copy"))
            return;
        platform::ClipboardContent const content = page_selection_content(*tab);
        if (!content.text.empty())
            write_clipboard_content(content);
    }

    // The clipboard's text typed into whatever has focus.
    void paste()
    {
        if (pages_in_engines && !address_focus) {
            // Into the page's field, by the page's engine.
            if (!find_focus && !palette_open) {
                if (page_threads) {
                    with_clipboard([this](std::optional<platform::ClipboardContent> clip) {
                        ask_front_now([clip](Browser& shell) {
                            shell.m_impl->clipboard_told = clip;
                            shell.m_impl->clipboard_fresh = true;
                            shell.m_impl->paste();
                        });
                    });
                } else {
                    ask_front([](Browser& shell) { shell.m_impl->paste(); });
                }
            }
            return;
        }
        // A page's engine of its own thread: the shell reads, and hands it
        // what it read.
        if (engine_self && engine_self->threaded && !std::exchange(clipboard_fresh, false)) {
            ask_shell([](Impl& shell, std::size_t tab) { shell.paste_into_page(tab); });
            return;
        }
        // The window's own fields (the address, find, the palette), in a
        // window whose pages have threads: read without waiting, then typed.
        if (page_threads && !engine_self) {
            with_clipboard([this](std::optional<platform::ClipboardContent> clip) {
                if (clip)
                    paste_content(*clip);
            });
            return;
        }
        std::optional<platform::ClipboardContent> const content = read_clipboard_content();
        if (content)
            paste_content(*content);
    }

    void paste_content(platform::ClipboardContent const& pasted)
    {
        std::optional<platform::ClipboardContent> const content = pasted;
        if (content->text.empty() && content->html.empty() && content->png.empty())
            return;
        if (!address_focus) {
            // Into a rich editor: what the reader's Ctrl+V does, by the menu.
            Tab* const tab = active_tab();
            if (std::optional<EditingFocus> const editing = tab ? editing_focus(*tab) : std::nullopt) {
                if (page_took_clipboard(*tab, "paste", &*content))
                    return;
                script_started = std::chrono::steady_clock::now();
                editing->realm->paste_into_editing_host({ content->text, content->html });
                edited(*tab);
                return;
            }
        }
        std::string const* const text = &content->text;
        Tab* const with_control = address_focus ? nullptr : tab_with_focused_control();
        bool const into_control = with_control != nullptr;
        if (!address_focus && !into_control)
            return;
        // The field's page hears the paste whatever it holds (a picture
        // alone, too), and may take it.
        if (into_control && page_took_clipboard(*with_control, "paste", &*content))
            return;
        if (text->empty())
            return;
        if (into_control) {
            dom::Element const& control = *with_control->controls.focused;
            if (layout::is_text_kind(layout::control_kind(control)))
                field_insert(*with_control, control, decode_utf8(*text), "insertFromPaste");
            return;
        }
        for (char32_t const c : decode_utf8(*text)) {
            if (c >= 0x20 && c != 0x7F)
                text_input(c);
        }
    }

    // --- Devtools --------------------------------------------------------------------

    static constexpr int tree_line_height = 16;

    struct TreeLine {
        int depth;
        dom::Node const* node;
        std::string text;
    };

    // The document as an outline: elements with their id and class, text
    // nodes as short quotes.
    static void build_tree(dom::Node const& node, int depth, std::vector<TreeLine>& lines)
    {
        for (dom::Node const* child : node.children()) {
            if (child->is_element()) {
                auto const& element = static_cast<dom::Element const&>(*child);
                std::string text = "<" + element.local_name();
                if (dom::Attr const* const id = element.find_attribute("id"))
                    text += " id=\"" + id->value + "\"";
                if (dom::Attr const* const classes = element.find_attribute("class"))
                    text += " class=\"" + classes->value + "\"";
                text += ">";
                lines.push_back(TreeLine { depth, child, std::move(text) });
                build_tree(*child, depth + 1, lines);
            } else if (child->is_text()) {
                std::string const snippet
                    = collapse_whitespace(static_cast<dom::Text const*>(child)->data);
                if (snippet.empty())
                    continue;
                lines.push_back(TreeLine { depth, child,
                    "\"" + (snippet.size() > 60 ? snippet.substr(0, 57) + "..." : snippet) + "\"" });
            }
        }
    }

    // The nearest element: the node itself, or a text node's parent.
    static dom::Element const* element_of(dom::Node const* node)
    {
        for (dom::Node const* current = node; current; current = current->parent()) {
            if (current->is_element())
                return static_cast<dom::Element const*>(current);
        }
        return nullptr;
    }

    // "tag#id.class.class" for the nearest element.
    static std::string node_summary(dom::Node const* node)
    {
        dom::Element const* const element = element_of(node);
        if (!element)
            return {};
        std::string summary = element->local_name();
        if (dom::Attr const* const id = element->find_attribute("id"))
            summary += "#" + id->value;
        if (dom::Attr const* const classes = element->find_attribute("class")) {
            std::string name;
            for (char const c : classes->value + " ") {
                if (c == ' ' || c == '\t' || c == '\n') {
                    if (!name.empty())
                        summary += "." + name;
                    name.clear();
                } else {
                    name += c;
                }
            }
        }
        return summary;
    }

    static layout::Fragment const* fragment_for(layout::Fragment const& fragment,
        dom::Element const* target)
    {
        if (fragment.element == target)
            return &fragment;
        for (layout::Fragment const& child : fragment.children) {
            if (layout::Fragment const* const found = fragment_for(child, target))
                return found;
        }
        return nullptr;
    }

    static std::string number_text(float value)
    {
        char buffer[32];
        std::snprintf(buffer, sizeof buffer, "%.2f", static_cast<double>(value));
        std::string text = buffer;
        while (text.size() > 1 && text.back() == '0')
            text.pop_back();
        if (!text.empty() && text.back() == '.')
            text.pop_back();
        return text;
    }

    static std::string length_text(css::LengthPercent const& length)
    {
        switch (length.kind) {
        case css::LengthPercent::Kind::Auto: return "auto";
        case css::LengthPercent::Kind::Px: return number_text(length.value) + "px";
        case css::LengthPercent::Kind::Percent: return number_text(length.value) + "%";
        case css::LengthPercent::Kind::Calc:
            return "calc(" + number_text(length.percent) + "% "
                + (length.value < 0 ? "- " + number_text(-length.value) : "+ " + number_text(length.value)) + "px)";
        case css::LengthPercent::Kind::Math:
            return css::expression_text(length.expression, [](float v) { return number_text(v) + "px"; }, [](float v) { return number_text(v); });
        case css::LengthPercent::Kind::MinContent: return "min-content";
        case css::LengthPercent::Kind::MaxContent: return "max-content";
        case css::LengthPercent::Kind::FitContent: return "fit-content";
        }
        return "?";
    }

    static std::string color_text(Color color)
    {
        char buffer[16];
        if (color.a == 255)
            std::snprintf(buffer, sizeof buffer, "#%02x%02x%02x", color.r, color.g, color.b);
        else
            std::snprintf(buffer, sizeof buffer, "#%02x%02x%02x%02x", color.r, color.g, color.b, color.a);
        return buffer;
    }

    static char const* overflow_text(css::Overflow overflow)
    {
        switch (overflow) {
        case css::Overflow::Visible: return "visible";
        case css::Overflow::Clip: return "clip";
        case css::Overflow::Hidden: return "hidden";
        case css::Overflow::Auto: return "auto";
        case css::Overflow::Scroll: return "scroll";
        }
        return "visible";
    }

    static char const* display_text(css::Display display)
    {
        switch (display) {
        case css::Display::Block: return "block";
        case css::Display::Inline: return "inline";
        case css::Display::ListItem: return "list-item";
        case css::Display::FlowRoot: return "flow-root";
        case css::Display::Flex: return "flex";
        case css::Display::Grid: return "grid";
        case css::Display::InlineBlock: return "inline-block";
        case css::Display::InlineFlex: return "inline-flex";
        case css::Display::InlineGrid: return "inline-grid";
        case css::Display::Table: return "table";
        case css::Display::InlineTable: return "inline-table";
        case css::Display::TableRowGroup: return "table-row-group";
        case css::Display::TableHeaderGroup: return "table-header-group";
        case css::Display::TableFooterGroup: return "table-footer-group";
        case css::Display::TableRow: return "table-row";
        case css::Display::TableCell: return "table-cell";
        case css::Display::TableCaption: return "table-caption";
        case css::Display::TableColumnGroup: return "table-column-group";
        case css::Display::TableColumn: return "table-column";
        case css::Display::Contents: return "contents";
        case css::Display::None: return "none";
        }
        return "?";
    }

    // What the styles pane says about the inspected node.
    std::vector<std::string> style_lines(Tab const& tab) const
    {
        std::vector<std::string> lines;
        dom::Element const* const element = element_of(tab.inspected);
        if (!element) {
            lines.push_back("Click the page, or a line of the tree, to inspect an element.");
            return lines;
        }
        lines.push_back(node_summary(element));
        if (layout::Fragment const* const box = fragment_for(tab.layout.root, element))
            lines.push_back("box " + number_text(box->x) + "," + number_text(box->y) + "  "
                + number_text(box->width) + " x " + number_text(box->height));
        else
            lines.push_back("box inline");
        auto const it = tab.styles.find(element);
        if (it == tab.styles.end())
            return lines;
        css::ComputedStyle const& s = it->second;
        std::string display = std::string("display ") + display_text(s.display);
        if (s.floating != css::Float::None)
            display += std::string("  float ") + (s.floating == css::Float::Left ? "left" : "right");
        if (s.overflow != css::Overflow::Visible) {
            display += std::string("  overflow ") + overflow_text(s.overflow_x);
            if (s.overflow_y != s.overflow_x)
                display += std::string(" ") + overflow_text(s.overflow_y);
        }
        lines.push_back(display);
        lines.push_back("width " + length_text(s.width) + "  height " + length_text(s.height));
        lines.push_back("margin " + length_text(s.margin_top) + " " + length_text(s.margin_right) + " "
            + length_text(s.margin_bottom) + " " + length_text(s.margin_left));
        lines.push_back("padding " + length_text(s.padding_top) + " " + length_text(s.padding_right) + " "
            + length_text(s.padding_bottom) + " " + length_text(s.padding_left));
        lines.push_back("border " + number_text(s.border_top.width) + " " + number_text(s.border_right.width)
            + " " + number_text(s.border_bottom.width) + " " + number_text(s.border_left.width));
        std::string const family
            = s.font_family && !s.font_family->empty() ? s.font_family->front() : "(default)";
        lines.push_back("font " + family + " " + number_text(s.font_size) + "px" + (s.bold() ? " bold" : "")
            + (s.font_style == css::FontStyle::Italic ? " italic" : "")
            + (s.font_style == css::FontStyle::Oblique ? " oblique" : "") + "  line-height "
            + number_text(s.line_height_px()));
        lines.push_back("color " + color_text(s.color) + "  background " + color_text(s.background_color));
        if (s.display == css::Display::Flex || s.display == css::Display::InlineFlex) {
            bool const row = s.flex_direction == css::FlexDirection::Row
                || s.flex_direction == css::FlexDirection::RowReverse;
            lines.push_back(std::string("flex ") + (row ? "row" : "column")
                + (s.flex_wrap != css::FlexWrap::NoWrap ? " wrap" : ""));
        }
        return lines;
    }

    // Selects a node, keeping its line in view.
    void inspect(Tab& tab, dom::Node const* node)
    {
        tab.inspected = node;
        std::vector<TreeLine> lines;
        if (tab.document)
            build_tree(*tab.document, 0, lines);
        ChromeLayout const c = layout_chrome();
        int const visible = std::max(1, c.devtools_tree.height / tree_line_height);
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (lines[i].node != node)
                continue;
            int const index = static_cast<int>(i);
            if (index < tab.tree_scroll || index >= tab.tree_scroll + visible)
                tab.tree_scroll = std::max(0, index - visible / 2);
            break;
        }
        dirty.mark();
    }

    // The element under a window point: what is uppermost there.
    void inspect_at(Tab& tab, int x, int y)
    {
        if (std::optional<std::pair<float, float>> const point = page_point(x, y))
            inspect_page_point(tab, point->first, point->second);
    }

    void inspect_page_point(Tab& tab, float px, float py)
    {
        if (dom::Element const* const element = target_at(tab.layout.root, px, py, tab.styles))
            inspect(tab, element);
    }

    void inspect_tree_line(Tab& tab, int y)
    {
        ChromeLayout const c = layout_chrome();
        std::vector<TreeLine> lines;
        if (tab.document)
            build_tree(*tab.document, 0, lines);
        int const index = tab.tree_scroll + (y - c.devtools_tree.y) / tree_line_height;
        if (index >= 0 && static_cast<std::size_t>(index) < lines.size())
            inspect(tab, lines[static_cast<std::size_t>(index)].node);
    }

    void toggle_devtools() { set_devtools(!devtools_open); }

    // The panel is the window's: open over every tab's page, or over none.
    // Where the pages are in engines each draws it under its own page, the
    // shell that keeps the chrome says which way it is, and a page that
    // opens it (Inspect, in its own menu) says so to the shell.
    void set_devtools(bool open)
    {
        if (devtools_open == open)
            return;
        devtools_open = open;
        if (pages_in_engines) {
            tell_pages([open](Browser& shell) { shell.m_impl->set_devtools(open); });
            dirty.mark();
            return;
        }
        if (engine_self)
            ask_shell([open](Impl& shell, std::size_t) { shell.set_devtools(open); });
        if (Tab* const tab = active_tab())
            set_scroll(*tab, tab->scroll_y); // the content is shorter or taller now
        dirty.mark();
    }

    // --- Keyboard link-hints ---------------------------------------------------------

    // A label on every link with a run in view, in reading order, from a
    // home-row alphabet with as many letters as the count needs.
    void start_hints(Tab& tab)
    {
        hints.clear();
        hint_typed.clear();
        HistoryEntry const* const entry = tab.current();
        if (!entry)
            return;
        ChromeLayout const c = layout_chrome();
        float const top = static_cast<float>(tab.scroll_y);
        float const bottom = top + static_cast<float>(c.content.height);
        net::Url const base = base_of(tab, *entry);
        std::vector<dom::Element const*> seen;
        for (layout::TextRun const* const run : tab.runs) {
            if (run->text.empty())
                continue;
            text::FaceMetrics const metrics = run_metrics(*run);
            if (run->baseline_y + metrics.descent < top || run->baseline_y - metrics.ascent > bottom)
                continue;
            dom::Element const* anchor = nullptr;
            for (dom::Node const* node = run->element; node; node = node->parent()) {
                if (!node->is_element())
                    continue;
                auto const& element = static_cast<dom::Element const&>(*node);
                if (element.is_html("a") && element.find_attribute("href")) {
                    anchor = &element;
                    break;
                }
            }
            if (!anchor || std::find(seen.begin(), seen.end(), anchor) != seen.end())
                continue;
            std::optional<net::Url> const url
                = net::parse_url(anchor->find_attribute("href")->value, &base);
            if (!url)
                continue;
            seen.push_back(anchor);
            hints.push_back(Hint { {}, *url, run->x, run->baseline_y - metrics.ascent });
        }
        if (hints.empty())
            return;
        static constexpr char alphabet[] = "asdfghjkl";
        std::size_t length = 1;
        std::size_t room = 9;
        while (room < hints.size()) {
            room *= 9;
            ++length;
        }
        for (std::size_t i = 0; i < hints.size(); ++i) {
            std::string label(length, 'a');
            std::size_t value = i;
            for (std::size_t k = length; k > 0; --k) {
                label[k - 1] = alphabet[value % 9];
                value /= 9;
            }
            hints[i].label = label;
        }
        hints_active = true;
        dirty.mark();
    }

    void stop_hints()
    {
        if (!hints_active && hints.empty())
            return;
        hints_active = false;
        hints.clear();
        hint_typed.clear();
        dirty.mark();
    }

    // A letter narrows the labels; the full label follows its link; a
    // letter no label starts with begins again; Escape puts them away.
    void hint_key(KeyEvent const& key)
    {
        if (key.key == Key::Escape) {
            stop_hints();
            return;
        }
        if (key.key == Key::Backspace) {
            if (!hint_typed.empty())
                hint_typed.pop_back();
            dirty.mark();
            return;
        }
        if (key.key != Key::Letter || key.ctrl || key.alt)
            return;
        hint_typed += static_cast<char>(to_ascii_lowercase(key.letter));
        bool any = false;
        for (Hint const& hint : hints) {
            if (hint.label == hint_typed) {
                net::Url const url = hint.url;
                stop_hints();
                open(url);
                return;
            }
            if (hint.label.compare(0, hint_typed.size(), hint_typed) == 0)
                any = true;
        }
        if (!any)
            hint_typed.clear();
        dirty.mark();
    }

    // --- Reader mode -----------------------------------------------------------------

    // A page fetched from the web, a file or a data: URL can be read; the
    // shell's own pages cannot. A reader page can always be left.
    bool reader_available() const
    {
        Tab const* const tab = active_tab();
        HistoryEntry const* const entry = tab ? tab->current() : nullptr;
        if (!entry)
            return false;
        if (entry->url.scheme == "reader")
            return true;
        std::string const& scheme = entry->final_url.scheme;
        return !entry->internal
            && (is_web_scheme(scheme) || scheme == "file" || scheme == "data");
    }

    // Into reader mode for the current page, or back out of it.
    void toggle_reader()
    {
        Tab* const tab = active_tab();
        HistoryEntry const* const entry = tab ? tab->current() : nullptr;
        if (!entry || !reader_available())
            return;
        if (entry->url.scheme == "reader") {
            if (std::optional<net::Url> const inner = net::parse_url(entry->url.serialize_path()))
                queue(active, *inner, Mode::Push);
            return;
        }
        if (std::optional<net::Url> const url = net::parse_url("reader:" + entry->final_url.serialize()))
            queue(active, *url, Mode::Push);
    }

    // --- Find in page ----------------------------------------------------------------

    // A translucent band over the runs between two positions.
    // Translucent bands over a stretch of runs, on a picture of the document
    // seen from `scroll_y` down.
    // `selection` leaves out text the page made unselectable (user-select:
    // none); a find band covers every match.
    static void paint_bands(Bitmap& content, std::vector<layout::TextRun const*> const& runs, TextPosition start,
        TextPosition end, Color color, float scroll_y, bool selection = false)
    {
        for (std::size_t i = start.run; i <= end.run && i < runs.size(); ++i) {
            layout::TextRun const& run = *runs[i];
            if (selection && !selectable(run))
                continue;
            std::size_t const from = i == start.run ? std::min(start.offset, run.text.size()) : 0;
            std::size_t const to = i == end.run ? std::min(end.offset, run.text.size()) : run.text.size();
            if (to <= from)
                continue;
            text::FaceMetrics const metrics = run_metrics(run);
            float const x1 = run.x + prefix_width(run, from);
            float const x2 = run.x + prefix_width(run, to);
            float const top = run.baseline_y - metrics.ascent - scroll_y;
            content.fill_rect(Rect { static_cast<int>(x1 + 0.5f), static_cast<int>(top + 0.5f),
                                  static_cast<int>(x2 - x1 + 0.5f),
                                  static_cast<int>(metrics.ascent + metrics.descent + 0.5f) },
                color);
        }
    }

    // A line under the text between two positions (an input method's
    // composing text), just under the baseline.
    static void paint_underlines(Bitmap& content, std::vector<layout::TextRun const*> const& runs, TextPosition start, TextPosition end,
        Color color, float offset_x, float scroll_y, int thickness)
    {
        for (std::size_t i = start.run; i <= end.run && i < runs.size(); ++i) {
            layout::TextRun const& run = *runs[i];
            std::size_t const from = i == start.run ? std::min(start.offset, run.text.size()) : 0;
            std::size_t const to = i == end.run ? std::min(end.offset, run.text.size()) : run.text.size();
            if (to <= from)
                continue;
            text::FaceMetrics const metrics = run_metrics(run);
            float const x1 = offset_x + run.x + prefix_width(run, from);
            float const x2 = offset_x + run.x + prefix_width(run, to);
            float const y = run.baseline_y + std::max(1.0f, metrics.descent * 0.4f) - scroll_y;
            content.fill_rect(Rect { static_cast<int>(x1 + 0.5f), static_cast<int>(y + 0.5f), static_cast<int>(x2 - x1 + 0.5f), thickness }, color);
        }
    }

    static void paint_bands(Bitmap& content, Tab const& tab, TextPosition start, TextPosition end, Color color,
        bool selection = false)
    {
        paint_bands(content, tab.runs, start, end, color, static_cast<float>(tab.scroll_y), selection);
    }

    // The editing keys the find box takes — Backspace, Delete, Left, Right,
    // Home, End — over a UTF-8 string with a byte caret and a select-all
    // flag. True when the key was one of those.
    static bool edit_text(std::string& text, std::size_t& caret, bool& select_all, KeyEvent const& key)
    {
        switch (key.key) {
        case Key::Backspace:
            if (select_all) {
                text.clear();
                caret = 0;
                select_all = false;
            } else if (caret > 0) {
                std::size_t const previous = previous_code_point(text, caret);
                text.erase(previous, caret - previous);
                caret = previous;
            }
            return true;
        case Key::Delete:
            if (select_all) {
                text.clear();
                caret = 0;
                select_all = false;
            } else if (caret < text.size()) {
                text.erase(caret, next_code_point(text, caret) - caret);
            }
            return true;
        case Key::Left:
            if (select_all) {
                select_all = false;
                caret = 0;
            } else {
                caret = previous_code_point(text, caret);
            }
            return true;
        case Key::Right:
            if (select_all) {
                select_all = false;
                caret = text.size();
            } else {
                caret = next_code_point(text, caret);
            }
            return true;
        case Key::Home:
            select_all = false;
            caret = 0;
            return true;
        case Key::End:
            select_all = false;
            caret = text.size();
            return true;
        default:
            return false;
        }
    }

    // ASCII letters folded to lowercase; everything else as it is.
    static std::u32string folded(std::u32string_view text)
    {
        std::u32string out;
        out.reserve(text.size());
        for (char32_t const c : text)
            out.push_back(c < 0x80 ? to_ascii_lowercase(c) : c);
        return out;
    }

    // Every occurrence of the query in the tab's text, line by line; the
    // current match keeps its place while it still exists.
    void update_matches(Tab& tab)
    {
        if (pages_in_engines) {
            // The bar and its words are the shell's; what they match is the
            // page's to find, in its engine.
            if (tab.engine) {
                ask(tab, [open = find_open, query = find_query](Browser& shell) {
                    Impl& page = *shell.m_impl;
                    page.find_open = open;
                    page.find_query = query;
                    page.update_matches(page.tabs.front());
                    page.dirty.mark();
                });
            }
            return;
        }
        tab.matches.clear();
        if (!find_open || find_query.empty()) {
            tab.current_match = 0;
            return;
        }
        std::u32string const needle = folded(decode_utf8(find_query));
        std::size_t line_start = 0;
        while (line_start < tab.runs.size()) {
            std::size_t line_end = line_start + 1;
            while (line_end < tab.runs.size()
                && tab.runs[line_end]->baseline_y == tab.runs[line_start]->baseline_y)
                ++line_end;
            std::u32string line;
            std::vector<std::size_t> starts;
            for (std::size_t i = line_start; i < line_end; ++i) {
                starts.push_back(line.size());
                // Inert text is not found (HTML §6.3): kept as filler no
                // query matches, so the places after it stay where they are.
                layout::TextRun const& run = *tab.runs[i];
                if (run.style && run.style->inert)
                    line += std::u32string(run.text.size(), U'\uFFFF');
                else
                    line += folded(run.text);
            }
            auto const locate = [&](std::size_t index) {
                std::size_t run = 0;
                for (std::size_t k = 0; k < starts.size(); ++k) {
                    if (starts[k] <= index)
                        run = k;
                }
                return TextPosition { line_start + run, index - starts[run] };
            };
            for (std::size_t at = line.find(needle); at != std::u32string::npos;
                 at = line.find(needle, at + needle.size()))
                tab.matches.push_back(Match { locate(at), locate(at + needle.size()) });
            line_start = line_end;
        }
        if (tab.current_match >= tab.matches.size())
            tab.current_match = 0;
    }

    // Scrolls so the current match's line is in view.
    void scroll_to_match(Tab& tab)
    {
        if (pages_in_engines) {
            if (tab.engine)
                ask(tab, [](Browser& shell) { shell.m_impl->scroll_to_match(shell.m_impl->tabs.front()); });
            return;
        }
        if (tab.matches.empty())
            return;
        Match const& match = tab.matches[std::min(tab.current_match, tab.matches.size() - 1)];
        if (match.start.run >= tab.runs.size())
            return;
        layout::TextRun const& run = *tab.runs[match.start.run];
        text::FaceMetrics const metrics = run_metrics(run);
        // A match inside a box that scrolls is out of sight until that box
        // is moved, and moving the page alone would never show it. The
        // rectangle is read again after each box moves, since the ones
        // inside it travelled along.
        auto const box_of_run = [&] {
            return Rect { static_cast<int>(run.x),
                static_cast<int>(run.baseline_y - metrics.ascent), static_cast<int>(run.width) + 1,
                static_cast<int>(metrics.ascent + metrics.descent) + 1 };
        };
        std::vector<layout::Fragment const*> chain;
        if (scroll_chain(tab.layout.root, nullptr, &run, chain) && !chain.empty())
            reveal_within_boxes(tab, chain, box_of_run);
        Rect const at = box_of_run();
        ChromeLayout const c = layout_chrome();
        if (at.y >= tab.scroll_y && at.bottom() <= tab.scroll_y + c.content.height)
            return;
        set_scroll(tab, at.y - c.content.height / 3);
    }

    void focus_find(bool select_everything)
    {
        find_focus = true;
        find_select_all = select_everything && !find_query.empty();
        find_caret = find_query.size();
        dirty.mark();
    }

    void blur_find()
    {
        if (!find_focus)
            return;
        find_focus = false;
        find_select_all = false;
        dirty.mark();
    }

    void open_find()
    {
        find_open = true;
        blur_address();
        focus_find(true);
        if (Tab* const tab = active_tab()) {
            update_matches(*tab);
            scroll_to_match(*tab);
        }
        dirty.mark();
    }

    void close_find()
    {
        find_open = false;
        find_focus = false;
        find_select_all = false;
        for (Tab& tab : tabs)
            update_matches(tab);
        dirty.mark();
    }

    void find_step(int direction)
    {
        Tab* const tab = active_tab();
        if (tab && pages_in_engines) {
            ask(*tab, [direction](Browser& shell) { shell.m_impl->find_step(direction); });
            dirty.mark();
            return;
        }
        if (!tab || tab->matches.empty())
            return;
        std::size_t const count = tab->matches.size();
        tab->current_match = (tab->current_match + (direction > 0 ? 1 : count - 1)) % count;
        scroll_to_match(*tab);
        dirty.mark();
    }

    void refind()
    {
        if (Tab* const tab = active_tab(); tab && pages_in_engines) {
            ask(*tab, [open = find_open, query = find_query](Browser& shell) {
                Impl& page = *shell.m_impl;
                page.find_open = open;
                page.find_query = query;
                page.refind();
            });
            dirty.mark();
            return;
        }
        if (Tab* const tab = active_tab()) {
            tab->current_match = 0;
            update_matches(*tab);
            scroll_to_match(*tab);
        }
        dirty.mark();
    }

    void edit_find(KeyEvent const& key)
    {
        if (key.key == Key::Enter) {
            find_step(key.shift ? -1 : +1);
            return;
        }
        if (key.key == Key::Escape) {
            close_find();
            return;
        }
        if (edit_text(find_query, find_caret, find_select_all, key))
            refind();
    }

    void type_into_find(char32_t code_point)
    {
        if (find_select_all) {
            find_query.clear();
            find_caret = 0;
            find_select_all = false;
        }
        std::string utf8;
        append_utf8(utf8, code_point);
        find_query.insert(find_caret, utf8);
        find_caret += utf8.size();
        refind();
    }

    std::string find_status(Tab const& tab) const
    {
        if (pages_in_engines)
            return find_open && !find_query.empty() ? tab.page_find_status : std::string();
        if (!find_open || find_query.empty())
            return {};
        if (tab.matches.empty())
            return "No matches";
        return std::to_string(tab.current_match + 1) + " of " + std::to_string(tab.matches.size());
    }

    // --- Forms -----------------------------------------------------------------------

    Tab* tab_with_focused_control()
    {
        Tab* const tab = active_tab();
        return tab && tab->document && tab->controls.focused ? tab : nullptr;
    }

    layout::ControlState& state_of(Tab& tab, dom::Element const& control)
    {
        return tab.controls.states[&control];
    }

    // A control's checkedness or value changed: what :checked,
    // :placeholder-shown and the validity states read of it.
    static void restyle_control(dom::Element const& control)
    {
        const_cast<dom::Element&>(control).mark_style_self();
        control.document().note_state_change();
    }

    // A control's typed value changed: styled again only where the page's
    // selectors read values, so a keystroke elsewhere styles nothing.
    static void restyle_value(Tab& tab, dom::Element const& control)
    {
        if (tab.style_set && tab.style_set->uses().control_values)
            restyle_control(control);
    }

    // The control with the focus, told to its document too (it may be a
    // frame's): :focus, :focus-within and :focus-visible follow it.
    // A text control the reader edited and has now left, or pressed Enter
    // in: its change event, when its value is not what it was before the
    // edits (HTML §4.10.5.5 — the reader has committed the change).
    void commit_text_change(Tab& tab)
    {
        dom::Element const* const edited = std::exchange(tab.controls.edited, nullptr);
        if (!edited || !tab.document)
            return;
        std::string const before = std::move(tab.controls.value_before_edits);
        tab.controls.value_before_edits.clear();
        if (layout::control_value(*edited, &tab.controls) == before)
            return;
        if (bindings::Realm* const realm = tab.realm ? realm_for(tab, *edited) : nullptr) {
            realm->dispatch_event(const_cast<dom::Element*>(edited), "change", bindings::Realm::EventInit { true, false, false });
            ensure_fresh(tab);
        }
    }

    void focus_control(Tab& tab, dom::Element const* control, bool visible)
    {
        // What the reader typed in the control being left is committed
        // first: change comes before blur.
        if (tab.controls.edited && tab.controls.edited != control)
            commit_text_change(tab);
        dom::Element const* const previous = tab.controls.focused;
        if (previous == control) {
            if (control)
                control->document().set_focused(control, visible);
            return;
        }
        if (control)
            tab.focus_start = nullptr; // Tab goes on from the focus now
        // The focus update steps (HTML §6.6.4), each in its own document's
        // realm: the old chain is unfocused and hears blur and focusout while
        // the viewport has the focus, then the new chain is focused and hears
        // focus and focusin; the relatedTarget is the other element, where
        // both are in one document. Up the frame tree each frame's container
        // is its document's focused element (§6.6.1, the focus chain). A
        // listener that moves the focus meanwhile has the last word.
        if (previous) {
            for (dom::Element const* at = previous; at; at = frame_holding_in(tab.frames, at->document()))
                at->document().set_focused(nullptr, false);
            tab.controls.focused = nullptr;
            bindings::Realm* const from = previous->is_connected() ? realm_for(tab, *previous) : nullptr;
            if (from) {
                from->blurred(*previous, control);
                if (tab.controls.focused)
                    return;
            }
        }
        if (!control)
            return;
        tab.controls.focused = control;
        control->document().set_focused(control, visible);
        for (dom::Element const* at = frame_holding_in(tab.frames, control->document()); at; at = frame_holding_in(tab.frames, at->document()))
            at->document().set_focused(at, false);
        if (bindings::Realm* const to = realm_for(tab, *control))
            to->focused(*control, previous);
    }

    static std::string utf8_of(std::u32string const& text)
    {
        std::string out;
        for (char32_t const c : text)
            append_utf8(out, c);
        return out;
    }

    // Puts the caret at the end of a text control's value (a script's
    // "focus" verb, as typing would find it).
    void caret_to_end(Tab& tab, dom::Element const& control)
    {
        if (layout::is_text_kind(layout::control_kind(control))) {
            std::size_t const length = field_text(tab, control).size();
            dom::forms::TextSelection end;
            end.start = end.end = length;
            state_of(tab, control).selection = end;
        }
    }

    // --- File inputs (HTML §4.10.5.1.18) -------------------------------------------------

    // What a file input asks the chooser for: one file or several, a folder
    // (webkitdirectory), and the filters its accept attribute names — each
    // type or extension a filter of its own, and all of them together first.
    static platform::FileChoice file_choice_for(dom::Element const& control)
    {
        platform::FileChoice choice;
        choice.multiple = control.has_attribute("multiple");
        choice.directory = control.has_attribute("webkitdirectory");
        choice.title = choice.directory ? "Select a folder to upload" : choice.multiple ? "Open files" : "Open";
        if (dom::Attr const* const accept = control.find_attribute("accept")) {
            platform::FileFilter all;
            all.name = "Accepted files";
            std::string token;
            std::vector<std::string> tokens;
            for (char const c : accept->value + ",") {
                if (c == ',') {
                    std::size_t from = 0;
                    std::size_t to = token.size();
                    while (from < to && (token[from] == ' ' || token[from] == '\t'))
                        ++from;
                    while (to > from && (token[to - 1] == ' ' || token[to - 1] == '\t'))
                        --to;
                    std::string trimmed = token.substr(from, to - from);
                    for (char& ch : trimmed)
                        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                    if (!trimmed.empty())
                        tokens.push_back(trimmed);
                    token.clear();
                } else {
                    token += c;
                }
            }
            for (std::string const& accepted : tokens) {
                platform::FileFilter one;
                if (accepted.front() == '.') {
                    one.name = accepted.substr(1) + " files";
                    one.patterns.push_back("*" + accepted);
                    all.patterns.push_back("*" + accepted);
                } else if (accepted.find('/') != std::string::npos) {
                    one.name = accepted == "image/*" ? "Images" : accepted == "video/*" ? "Videos" : accepted == "audio/*" ? "Audio" : accepted;
                    one.mime_types.push_back(accepted);
                    all.mime_types.push_back(accepted);
                    // The common item dialog filters by pattern alone.
                    for (std::string const& pattern : platform::patterns_for_type(accepted)) {
                        one.patterns.push_back(pattern);
                        all.patterns.push_back(pattern);
                    }
                } else {
                    continue;
                }
                choice.filters.push_back(std::move(one));
            }
            if (choice.filters.size() > 1)
                choice.filters.insert(choice.filters.begin(), std::move(all));
        }
        return choice;
    }

    // A file input pressed (or its showPicker(), or a script's click() in a
    // user activation): the desktop's chooser, the shell's to open. One at a
    // time, as in every engine.
    void choose_files(Tab& tab, dom::Element const& control)
    {
        if (dom::forms::actually_disabled(control))
            return;
        platform::FileChoice choice = file_choice_for(control);
        if (engine_self) {
            ask_shell([control_ptr = &control, choice](Impl& shell, std::size_t at) { shell.open_file_chooser(at, control_ptr, choice); });
            return;
        }
        open_file_chooser(index_of(tab), &control, std::move(choice));
    }

    void open_file_chooser(std::size_t tab, dom::Element const* control, platform::FileChoice choice)
    {
        if (open_chooser || tab >= tabs.size())
            return;
        // The desktop's chooser; where there is none written, the window's own.
        std::unique_ptr<platform::FileChooser> chooser = file_chooser ? file_chooser(choice) : nullptr;
        if (!chooser)
            chooser = make_builtin_chooser(choice);
        open_chooser = OpenChooser { tab, control, std::move(chooser), std::move(choice) };
    }

    // The shell hears the chooser: the files go to the input's page (its
    // engine's, when it has one).
    bool hear_chooser()
    {
        if (!open_chooser)
            return false;
        bool heard = false;
        if (builtin_chooser && builtin_chooser->poll()) {
            dirty.mark();
            heard = true;
        }
        std::optional<std::vector<std::string>> paths = open_chooser->chooser->take_result();
        if (!paths && open_chooser->chooser->unavailable()) {
            // No chooser on this desktop (no portal): the window's own.
            open_chooser->chooser = make_builtin_chooser(open_chooser->choice);
            return true;
        }
        if (!paths)
            return heard;
        std::size_t const tab = open_chooser->tab;
        dom::Element const* const control = open_chooser->control;
        if (builtin_chooser) {
            builtin_chooser_folder = builtin_chooser->folder();
            builtin_chooser = nullptr;
            dirty.mark();
        }
        open_chooser.reset();
        if (tab >= tabs.size())
            return true;
        if (Engine* const engine = tabs[tab].engine.get(); engine) {
            ask(tabs[tab], [control, chosen = std::move(*paths)](Browser& page) { page.m_impl->files_chosen(control, chosen); });
        } else {
            files_chosen(control, *paths);
        }
        return true;
    }

    // Whether an element is still in one of a tab's documents (compared by
    // address alone: a control the chooser was opened for may be gone).
    static bool holds_element(dom::Node const& root, dom::Element const* wanted)
    {
        if (&root == wanted)
            return true;
        for (dom::Node const* child : root.children()) {
            if (holds_element(*child, wanted))
                return true;
        }
        return false;
    }
    static bool frames_hold(DrawnFrames const& frames, dom::Element const* wanted)
    {
        for (auto const& [element, drawn] : frames) {
            if (drawn.view && drawn.view->document && (holds_element(*drawn.view->document, wanted) || frames_hold(drawn.view->frames, wanted)))
                return true;
        }
        return false;
    }

    // The chooser's answer at the page (§4.10.5.1.18 "update the file
    // selection"): the files chosen — input, then change, when they differ
    // from what there was — or cancel, when the reader chose none.
    void files_chosen(dom::Element const* control, std::vector<std::string> const& paths)
    {
        Tab* holder = nullptr;
        for (Tab& tab : tabs) {
            if (tab.document && (holds_element(*tab.document, control) || frames_hold(tab.frames, control))) {
                holder = &tab;
                break;
            }
        }
        if (!holder)
            return;
        Tab& tab = *holder;
        dom::Element& target = const_cast<dom::Element&>(*control);
        bindings::Realm* const realm = tab.realm ? realm_for(tab, *control) : nullptr;
        script_started = std::chrono::steady_clock::now();
        if (paths.empty()) {
            if (realm)
                realm->dispatch_event(&target, "cancel", bindings::Realm::EventInit { true, false, false });
            ensure_fresh(tab);
            dirty.mark();
            return;
        }
        std::vector<dom::forms::ChosenFile> files;
        for (std::string const& path : paths) {
            std::error_code error;
            std::filesystem::path const at(path);
            if (std::filesystem::is_directory(at, error)) {
                // A folder (webkitdirectory): its files, under it.
                for (auto it = std::filesystem::recursive_directory_iterator(at, std::filesystem::directory_options::skip_permission_denied, error);
                     !error && it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
                    if (!it->is_regular_file(error))
                        continue;
                    dom::forms::ChosenFile file = chosen_file(it->path().string());
                    file.relative = (at.filename() / std::filesystem::relative(it->path(), at, error)).generic_string();
                    files.push_back(std::move(file));
                }
                continue;
            }
            files.push_back(chosen_file(path));
        }
        layout::ControlState& state = state_of(tab, *control);
        bool const same = files.size() == state.files.size()
            && std::equal(files.begin(), files.end(), state.files.begin(), [](auto const& a, auto const& b) { return a.path == b.path && a.modified == b.modified; });
        state.files = std::move(files);
        ++state.files_version;
        restyle_control(*control);
        relayout(tab);
        dirty.mark();
        if (realm && !same) {
            realm->dispatch_event(&target, "input", bindings::Realm::EventInit { true, false, true });
            realm->dispatch_event(&target, "change", bindings::Realm::EventInit { true, false, false });
        }
        ensure_fresh(tab);
    }

    // A chosen file as the file system has it now.
    static dom::forms::ChosenFile chosen_file(std::string const& path)
    {
        dom::forms::ChosenFile file;
        file.path = path;
        std::filesystem::path const at(path);
        file.name = at.filename().string();
        std::error_code error;
        std::uintmax_t const size = std::filesystem::file_size(at, error);
        file.size = error ? 0 : static_cast<std::uint64_t>(size);
        file.modified = std::max(0.0, dom::forms::file_modified_seconds(path));
        file.type = platform::type_of_file(file.name);
        return file;
    }

    // --- Text fields: the selection, typing, the clipboard ----------------------------

    // A text control's value as the reader edits it, in code points.
    std::u32string field_text(Tab& tab, dom::Element const& control)
    {
        return decode_utf8(layout::control_value(control, &tab.controls));
    }

    dom::forms::TextSelection field_selection(Tab& tab, dom::Element const& control)
    {
        std::size_t const length = field_text(tab, control).size();
        auto const it = tab.controls.states.find(&control);
        return it == tab.controls.states.end() ? dom::forms::TextSelection {}.clamped(length) : it->second.selection_in(length);
    }

    // A selection the reader made (a key, the pointer): kept, the page told —
    // selectionchange, and select when text is selected and `tell_select` —
    // and the control laid out again.
    void set_field_selection(Tab& tab, dom::Element const& control, dom::forms::TextSelection selection, bool tell_select = true,
        bool keep_goal = false)
    {
        std::size_t const length = field_text(tab, control).size();
        layout::ControlState& state = state_of(tab, control);
        dom::forms::TextSelection const before = state.selection_in(length);
        selection = selection.clamped(length);
        state.selection = selection;
        if (!keep_goal)
            state.goal_x.reset();
        if (before.same_range(selection))
            return;
        state.coalescing.clear(); // typing after a move is a step of its own
        if (tab.realm) {
            script_started = std::chrono::steady_clock::now();
            realm_for(tab, control)->text_control_selection_changed(const_cast<dom::Element&>(control), tell_select && !selection.collapsed());
        }
        relayout(tab);
        dirty.mark();
    }

    // Ctrl+A in a field: the whole of its value selected.
    void select_all_in_control(Tab& tab)
    {
        dom::Element const& control = *tab.controls.focused;
        if (!layout::is_text_kind(layout::control_kind(control)))
            return;
        dom::forms::TextSelection all;
        all.end = field_text(tab, control).size();
        set_field_selection(tab, control, all);
    }

    // Whether a text control's words are checked (HTML §6.8.4): its
    // spellcheck attribute, or the nearest ancestor's; by default a
    // textarea's and a text or search field's — not a password's, an
    // address's or a number's.
    static bool spell_checked(dom::Element const& control)
    {
        for (dom::Node const* node = &control; node; node = node->parent()) {
            if (!node->is_element())
                continue;
            if (dom::Attr const* const given = static_cast<dom::Element const*>(node)->find_attribute("spellcheck")) {
                std::string value = given->value;
                for (char& c : value)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (value == "false")
                    return false;
                if (value == "true" || value.empty())
                    break;
            }
        }
        if (control.is_html("textarea"))
            return true;
        if (!control.is_html("input"))
            return false;
        std::string const type = dom::forms::input_type(control);
        return type == "text" || type == "search";
    }

    // The control's misspelled words found again (its value changed, or it
    // took the focus, or the dictionary came).
    void spell_check_control(Tab& tab, dom::Element const& control)
    {
        if (!spell || !layout::is_text_kind(layout::control_kind(control)))
            return;
        layout::ControlState& state = state_of(tab, control);
        std::vector<std::pair<std::size_t, std::size_t>> found;
        if (spell->ready() && spell_checked(control))
            found = spell->misspelled(field_text(tab, control));
        if (found != state.misspelled) {
            state.misspelled = std::move(found);
            relayout(tab);
            dirty.mark();
        }
    }

    // The rows every editable place's menu ends with, as Firefox has them:
    // whether words are checked at all, and the language they are checked in
    // (a submenu of the dictionaries there are).
    void add_spelling_rows(std::vector<MenuItem>& items)
    {
        if (!spell)
            return;
        items.push_back({});
        MenuItem toggle = menu_item("Check spelling", {}, [this] {
            spell->set_enabled(!spell->enabled());
            spelling_changed();
        });
        toggle.checked = spell->enabled();
        items.push_back(std::move(toggle));
        MenuItem languages = menu_item("Languages", {}, [] {});
        std::string const current = spell->language();
        for (std::string const& language : spell->languages()) {
            MenuItem each = menu_item(language, {}, [this, language] {
                spell->set_language(language);
                spelling_changed();
            });
            each.checked = language == current;
            languages.children.push_back(std::move(each));
        }
        if (languages.children.empty())
            languages.enabled = false;
        items.push_back(std::move(languages));
    }

    // Every field and editor is checked again (and the dictionary watched
    // for, should a new language be on its way).
    void spelling_changed()
    {
        for (Tab& each : tabs) {
            each.editor_spelled_host = nullptr;
            if (each.document && each.controls.focused)
                spell_check_control(each, *each.controls.focused);
        }
        dirty.mark();
    }

    // Whether a rich editor's words are checked (HTML §6.8.4): by default
    // yes, unless the host or an element above it says spellcheck=false.
    static bool editor_spell_checked(dom::Element const& host)
    {
        for (dom::Node const* node = &host; node; node = node->parent()) {
            if (!node->is_element())
                continue;
            if (dom::Attr const* const given = static_cast<dom::Element const*>(node)->find_attribute("spellcheck")) {
                std::string value = given->value;
                for (char& c : value)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (value == "false")
                    return false;
                if (value == "true" || value.empty())
                    return true;
            }
        }
        return true;
    }

    // Elements a word may run on through (it is cut at any other: a
    // paragraph, a list item, a line break).
    static bool runs_inline(dom::Element const& element)
    {
        static constexpr std::string_view inline_tags[] = { "a", "abbr", "b", "bdi", "bdo", "cite", "code", "data", "dfn", "em", "font",
            "i", "kbd", "mark", "q", "s", "samp", "small", "span", "strike", "strong", "sub", "sup", "time", "u", "var" };
        for (std::string_view const tag : inline_tags) {
            if (element.is_html(tag))
                return true;
        }
        return false;
    }

    static std::uint32_t utf16_units_of(std::u32string_view text)
    {
        std::uint32_t units = 0;
        for (char32_t const c : text)
            units += c >= 0x10000 ? 2 : 1;
        return units;
    }

    // The rich editor with the focus, its words checked again if what they
    // were found for has moved: its text read as one (cut at its blocks),
    // the dictionary's misspellings mapped back to the nodes — less the word
    // the caret is in, which is being written yet. True when they changed.
    bool refresh_editor_spelling(Tab& tab)
    {
        std::optional<EditingFocus> const editing = editing_focus(tab);
        dom::Element const* const host = editing ? editing->host : nullptr;
        bool const checking = host && spell && spell->ready() && editor_spell_checked(*host);
        std::uint64_t const tree = checking ? editing->realm->tree_mutation_count() : 0;
        std::uint64_t const selection = checking ? editing->realm->selection_version() : 0;
        if (!checking) {
            if (tab.editor_misspelled.empty() && !tab.editor_spelled_host)
                return false;
            tab.editor_misspelled.clear();
            tab.editor_spelled_host = nullptr;
            return true;
        }
        if (host == tab.editor_spelled_host && tree == tab.editor_spelled_tree && selection == tab.editor_spelled_selection)
            return false;
        tab.editor_spelled_host = host;
        tab.editor_spelled_tree = tree;
        tab.editor_spelled_selection = selection;
        struct Piece {
            dom::Node const* node;
            std::size_t start;
            std::u32string text;
        };
        std::vector<Piece> pieces;
        std::u32string joined;
        auto const cut = [&joined] {
            if (!joined.empty() && joined.back() != U'\n')
                joined.push_back(U'\n');
        };
        auto const walk = [&](auto const& self, dom::Node const& node) -> void {
            if (joined.size() > 500000)
                return; // a book in one editor: what is past this is left unmarked
            if (node.is_text()) {
                std::u32string text = decode_utf8(data_of(node));
                pieces.push_back({ &node, joined.size(), text });
                joined += text;
                return;
            }
            if (!node.is_element())
                return;
            auto const& element = static_cast<dom::Element const&>(node);
            bool const block = !runs_inline(element);
            if (block)
                cut();
            for (dom::Node const* child : node.children())
                self(self, *child);
            if (block)
                cut();
        };
        walk(walk, *host);
        // The caret, as a place in the joined text.
        std::optional<std::size_t> caret_at;
        if (std::optional<bindings::Realm::SelectionPoints> const points = editing->realm->selection();
            points && points->focus && points->anchor == points->focus && points->anchor_offset == points->focus_offset) {
            for (Piece const& piece : pieces) {
                if (piece.node == points->focus)
                    caret_at = piece.start + code_points_in(data_of(*piece.node), points->focus_offset);
            }
        }
        std::vector<Tab::EditorMisspelling> found;
        for (auto const& [start, end] : spell->misspelled(joined)) {
            if (caret_at && *caret_at > start && *caret_at <= end)
                continue;
            for (Piece const& piece : pieces) {
                std::size_t const from = std::max(start, piece.start);
                std::size_t const to = std::min(end, piece.start + piece.text.size());
                if (from >= to)
                    continue;
                std::u32string_view const text = piece.text;
                found.push_back({ piece.node, utf16_units_of(text.substr(0, from - piece.start)), utf16_units_of(text.substr(0, to - piece.start)),
                    joined.substr(start, end - start) });
            }
        }
        bool const changed = found.size() != tab.editor_misspelled.size()
            || !std::equal(found.begin(), found.end(), tab.editor_misspelled.begin(), [](auto const& a, auto const& b) {
                   return a.node == b.node && a.from == b.from && a.to == b.to;
               });
        tab.editor_misspelled = std::move(found);
        return changed;
    }

    // The spell checker's red wave under the text between two positions.
    static void paint_waves(Bitmap& content, std::vector<layout::TextRun const*> const& runs, TextPosition start, TextPosition end,
        float offset_x, float scroll_y, float scale)
    {
        for (std::size_t i = start.run; i <= end.run && i < runs.size(); ++i) {
            layout::TextRun const& run = *runs[i];
            std::size_t const from = i == start.run ? std::min(start.offset, run.text.size()) : 0;
            std::size_t const to = i == end.run ? std::min(end.offset, run.text.size()) : run.text.size();
            if (to <= from)
                continue;
            text::FaceMetrics const metrics = run_metrics(run);
            int const x0 = static_cast<int>(std::lround(offset_x + run.x + prefix_width(run, from)));
            int const x1 = static_cast<int>(std::lround(offset_x + run.x + prefix_width(run, to)));
            int const top = static_cast<int>(std::lround(run.baseline_y + std::max(1.0f, metrics.descent * 0.25f) - scroll_y));
            // As the fields' (paint::Painter): a period of four device px, two tall.
            int const unit = std::max(1, static_cast<int>(std::lround(scale)));
            int const period = 4 * unit;
            for (int x = x0; x < x1; ++x) {
                int const phase = (x - x0) % period;
                int const rise = phase < period / 2 ? phase : period - phase;
                content.fill_rect(Rect { x, top + unit * 2 - rise * unit * 2 / std::max(1, period / 2), 1, unit }, Color::rgb(0xe0, 0x1b, 0x24));
            }
        }
    }

    // The dictionary came while a field had the focus: its words are checked.
    void hear_spell()
    {
        if (!spell || !spell->ready() || spell->version() == spell_seen)
            return;
        spell_seen = spell->version();
        for (Tab& tab : tabs) {
            tab.editor_spelled_host = nullptr;
            if (tab.document && tab.controls.focused)
                spell_check_control(tab, *tab.controls.focused);
        }
        dirty.mark();
    }

    // The maxlength the reader's typing stops at, in UTF-16 code units.
    static std::optional<std::size_t> max_length_of(dom::Element const& control)
    {
        dom::Attr const* const limit = control.find_attribute("maxlength");
        if (!limit)
            return std::nullopt;
        char* end = nullptr;
        long const value = std::strtol(limit->value.c_str(), &end, 10);
        if (end == limit->value.c_str() || value < 0)
            return std::nullopt;
        return static_cast<std::size_t>(value);
    }

    // An edit of a text control by the reader (Input Events §4): beforeinput
    // at the control, which the page may cancel; [start, end) replaced by
    // `with` — an insertion cut to the maxlength — and the caret after it,
    // or what was put in selected; then input. False when nothing changed.
    bool field_edit(Tab& tab, dom::Element const& control, std::string_view input_type, std::size_t start, std::size_t end,
        std::u32string with, bool select_inserted = false)
    {
        if (control.has_attribute("disabled") || control.has_attribute("readonly"))
            return false;
        std::u32string text = field_text(tab, control);
        start = std::min(start, text.size());
        end = std::clamp(end, start, text.size());
        if (!with.empty())
            with = std::u32string(field_edit::within_max_length(text, start, end, with, max_length_of(control)));
        if (start == end && with.empty())
            return false;
        // The first edit since the value was committed: what it was is
        // kept, for the change event owed when the reader is done.
        if (tab.controls.edited != &control) {
            commit_text_change(tab);
            tab.controls.edited = &control;
            tab.controls.value_before_edits = layout::control_value(control, &tab.controls);
        }
        bindings::Realm* const realm = tab.realm ? realm_for(tab, control) : nullptr;
        bindings::InputInit init;
        init.input_type = std::string(input_type);
        if (input_type.starts_with("insert"))
            init.data = utf8_of(with);
        dom::Element& target = const_cast<dom::Element&>(control);
        if (realm) {
            script_started = std::chrono::steady_clock::now();
            bool const proceed = realm->dispatch_input_event(target, "beforeinput", init);
            ensure_fresh(tab);
            if (!proceed || !tab.document) {
                dirty.mark();
                return false;
            }
            // The page may have moved the value under the edit: it is made
            // to the value as it stands, held within it.
            text = field_text(tab, control);
            start = std::min(start, text.size());
            end = std::clamp(end, start, text.size());
        }
        layout::ControlState& state = state_of(tab, control);
        // A run of typing, or of deleting backward, is one step to undo.
        bool const joins = (input_type == "insertText" || input_type == "deleteContentBackward") && state.coalescing == input_type;
        if (!joins) {
            state.undo.push_back({ utf8_of(text), state.selection_in(text.size()) });
            if (state.undo.size() > 100)
                state.undo.erase(state.undo.begin());
        }
        state.redo.clear();
        field_edit::Edit const edit = field_edit::replace(text, start, end, with);
        state.value = utf8_of(edit.text);
        dom::forms::TextSelection after;
        after.start = select_inserted ? start : edit.caret;
        after.end = edit.caret;
        state.selection = after;
        state.goal_x.reset();
        state.coalescing = std::string(input_type);
        restyle_value(tab, control);
        spell_check_control(tab, control);
        relayout(tab);
        dirty.mark();
        if (realm) {
            script_started = std::chrono::steady_clock::now();
            realm->dispatch_input_event(target, "input", init);
            realm->text_control_selection_changed(target, false);
            ensure_fresh(tab);
        }
        return true;
    }

    // Ctrl+Z and Ctrl+Y in a text control: the value and selection before
    // the last edit (historyUndo), or after the one undone (historyRedo).
    void field_history(Tab& tab, dom::Element const& control, bool undo)
    {
        if (control.has_attribute("disabled") || control.has_attribute("readonly"))
            return;
        layout::ControlState& state = state_of(tab, control);
        std::vector<layout::ControlState::Step>& from = undo ? state.undo : state.redo;
        if (from.empty())
            return;
        bindings::Realm* const realm = tab.realm ? realm_for(tab, control) : nullptr;
        bindings::InputInit init;
        init.input_type = undo ? "historyUndo" : "historyRedo";
        dom::Element& target = const_cast<dom::Element&>(control);
        if (realm) {
            script_started = std::chrono::steady_clock::now();
            bool const proceed = realm->dispatch_input_event(target, "beforeinput", init);
            ensure_fresh(tab);
            if (!proceed || !tab.document) {
                dirty.mark();
                return;
            }
        }
        layout::ControlState& now = state_of(tab, control);
        std::vector<layout::ControlState::Step>& source = undo ? now.undo : now.redo;
        if (source.empty())
            return;
        layout::ControlState::Step const step = source.back();
        source.pop_back();
        std::u32string const text = field_text(tab, control);
        (undo ? now.redo : now.undo).push_back({ utf8_of(text), now.selection_in(text.size()) });
        now.value = step.value;
        now.selection = step.selection;
        now.coalescing.clear();
        now.goal_x.reset();
        restyle_value(tab, control);
        relayout(tab);
        dirty.mark();
        if (realm) {
            script_started = std::chrono::steady_clock::now();
            realm->dispatch_input_event(target, "input", init);
            realm->text_control_selection_changed(target, false);
            ensure_fresh(tab);
        }
    }

    // The focused text control's box as laid out, and where its layout's
    // coordinates are in the window (the frame it is in moved by where that
    // frame's document stands).
    struct FieldBox {
        layout::Fragment const* fragment = nullptr;
        float ox = 0;
        float oy = 0;
    };
    std::optional<FieldBox> field_box(Tab& tab, dom::Element const& control)
    {
        std::vector<FrameStep> const chain = frames_to(tab, frame_holding_in(tab.frames, control.document()));
        layout::Fragment const& root = chain.empty() ? tab.layout.root : chain.back().view->layout.root;
        auto const [ox, oy] = origin_of(chain);
        layout::Fragment const* const box = fragment_for(root, &control);
        if (!box || !box->control)
            return std::nullopt;
        return FieldBox { box, static_cast<float>(ox), static_cast<float>(oy) };
    }

    // The window point in a field's layout coordinates.
    std::pair<float, float> field_point(Tab& tab, FieldBox const& box, int x, int y)
    {
        ChromeLayout const c = layout_chrome();
        return { static_cast<float>(x - c.content.x) - box.ox, static_cast<float>(y - c.content.y + tab.scroll_y) - box.oy };
    }

    // The boundary of a shown line nearest a layout x.
    static std::size_t nearest_stop(layout::Fragment::ControlBox::TextLine const& line, float x)
    {
        std::size_t best = 0;
        float distance = std::numeric_limits<float>::max();
        for (std::size_t i = 0; i < line.stops.size(); ++i) {
            float const d = std::abs(line.stops[i] - x);
            if (d < distance) {
                distance = d;
                best = i;
            }
        }
        return line.from + best;
    }

    // Where in a focused field's value a window point falls: the line under
    // it (the first or last shown when it is above or below them), the
    // boundary nearest it there.
    std::optional<std::size_t> field_index_at(Tab& tab, dom::Element const& control, int x, int y)
    {
        std::optional<FieldBox> const box = field_box(tab, control);
        if (!box)
            return std::nullopt;
        std::vector<layout::Fragment::ControlBox::TextLine> const& lines = box->fragment->control->lines;
        if (lines.empty())
            return 0;
        auto const [px, py] = field_point(tab, *box, x, y);
        layout::Fragment::ControlBox::TextLine const* line = &lines.back();
        for (auto const& candidate : lines) {
            if (py < candidate.bottom) {
                line = &candidate;
                break;
            }
        }
        if (!line->stops.empty())
            return nearest_stop(*line, px);
        // A field without the focus has its lines but no stops: its text run
        // on the line is measured instead.
        for (layout::TextRun const& run : box->fragment->runs) {
            if (run.baseline_y < line->top || run.baseline_y > line->bottom + 1)
                continue;
            std::size_t best = 0;
            float distance = std::abs(run.x - px);
            for (std::size_t i = 1; i <= run.text.size(); ++i) {
                float const d = std::abs(run.x + prefix_width(run, i) - px);
                if (d < distance) {
                    distance = d;
                    best = i;
                }
            }
            return line->from + best;
        }
        return line->from;
    }

    // Where a caret at a value index of a field stands, in the window: its
    // x and the top and height of its line (stops where it has them, its
    // run measured where not).
    std::optional<Rect> field_caret_rect(Tab& tab, dom::Element const& control, std::size_t at)
    {
        std::optional<FieldBox> const box = field_box(tab, control);
        if (!box)
            return std::nullopt;
        layout::Fragment::ControlBox const& c = *box->fragment->control;
        layout::Fragment::ControlBox::TextLine const* line = line_holding(c, at);
        if (!line && !c.lines.empty() && at >= c.lines.back().to)
            line = &c.lines.back();
        float x = 0;
        float top = c.y;
        float tall = c.height;
        if (line) {
            top = line->top;
            tall = line->bottom - line->top;
            if (!line->stops.empty()) {
                x = line->stops[std::min(at - line->from, line->stops.size() - 1)];
            } else {
                x = c.x + 4;
                for (layout::TextRun const& run : box->fragment->runs) {
                    if (run.baseline_y >= line->top && run.baseline_y <= line->bottom + 1) {
                        x = run.x + prefix_width(run, std::min(at - line->from, run.text.size()));
                        break;
                    }
                }
            }
        } else {
            x = c.x + 4;
        }
        ChromeLayout const chrome = layout_chrome();
        return Rect { chrome.content.x + static_cast<int>(std::lround(x + box->ox)),
            chrome.content.y + static_cast<int>(std::lround(top + box->oy)) - tab.scroll_y, 1, std::max(1, static_cast<int>(std::lround(tall))) };
    }

    // Whether a window point is on a focused field's selected text.
    bool on_field_selection(Tab& tab, dom::Element const& control, int x, int y)
    {
        std::optional<FieldBox> const box = field_box(tab, control);
        if (!box)
            return false;
        auto const [px, py] = field_point(tab, *box, x, y);
        for (layout::Fragment::ControlBox::Span const& span : box->fragment->control->selected) {
            if (px >= span.x0 && px < span.x1 && py >= span.top && py < span.bottom)
                return true;
        }
        return false;
    }

    // The shown line a value index is on (an index at a soft wrap belongs
    // to the line it starts), or null when it is scrolled out of view.
    static layout::Fragment::ControlBox::TextLine const* line_holding(layout::Fragment::ControlBox const& box, std::size_t at)
    {
        for (std::size_t i = 0; i < box.lines.size(); ++i) {
            auto const& line = box.lines[i];
            bool const last = i + 1 == box.lines.size() || box.lines[i + 1].from > line.to;
            if (at >= line.from && (at < line.to || (at == line.to && (last || box.lines[i + 1].from != at))))
                return &line;
        }
        return nullptr;
    }

    // A textarea's caret moved a line up or down, at the column it started
    // from; past the first line it goes to the start, past the last to the
    // end. A line scrolled out of view is scrolled into it first.
    std::size_t field_line_move(Tab& tab, dom::Element const& control, std::size_t at, bool up)
    {
        std::u32string const text = field_text(tab, control);
        for (int attempt = 0; attempt < 2; ++attempt) {
            std::optional<FieldBox> const box = field_box(tab, control);
            if (!box)
                return at;
            layout::Fragment::ControlBox const& c = *box->fragment->control;
            layout::Fragment::ControlBox::TextLine const* const line = line_holding(c, at);
            if (!line)
                return at;
            std::size_t const index = static_cast<std::size_t>(line - c.lines.data());
            layout::ControlState& state = state_of(tab, control);
            float const x = state.goal_x ? *state.goal_x : line->stops[std::min(at - line->from, line->stops.size() - 1)];
            state.goal_x = x;
            if (up && index > 0)
                return nearest_stop(c.lines[index - 1], x);
            if (!up && index + 1 < c.lines.size())
                return nearest_stop(c.lines[index + 1], x);
            // The line beyond is out of view, or there is none.
            std::size_t const first = state.first_shown;
            if (up && first == 0)
                return 0;
            if (!up && first + c.lines.size() >= c.line_count)
                return text.size();
            state.first_shown = up ? first - 1 : first + 1;
            relayout(tab);
        }
        return at;
    }

    // Home and End in a textarea: the shown line's start and end.
    std::size_t field_line_edge(Tab& tab, dom::Element const& control, std::size_t at, bool end)
    {
        if (std::optional<FieldBox> const box = field_box(tab, control)) {
            if (layout::Fragment::ControlBox::TextLine const* const line = line_holding(*box->fragment->control, at))
                return end ? line->to : line->from;
        }
        std::pair<std::size_t, std::size_t> const hard = field_edit::line_at(field_text(tab, control), at);
        return end ? hard.second : hard.first;
    }

    // A key in a focused text control: the caret and selection moved, text
    // deleted, a line break put in, the history stepped. True when it was
    // the control's.
    bool field_key(Tab& tab, dom::Element const& control, KeyEvent const& key)
    {
        using layout::ControlKind;
        ControlKind const kind = layout::control_kind(control);
        if (!layout::is_text_kind(kind) || key.alt)
            return false;
        bool const textarea = kind == ControlKind::TextArea;
        std::u32string const text = field_text(tab, control);
        dom::forms::TextSelection const selection = field_selection(tab, control);
        std::size_t const focus = selection.focus();
        // A password's words are not shown: a word move goes to its ends.
        bool const words = key.ctrl && kind != ControlKind::Password;
        auto const move = [&](std::size_t to, bool keep_goal = false) {
            set_field_selection(tab, control, field_edit::moved(selection, to, key.shift), true, keep_goal);
            return true;
        };
        if (key.ctrl && key.key == Key::Letter) {
            switch (key.letter) {
            case U'A': select_all_in_control(tab); return true;
            case U'Z': field_history(tab, control, !key.shift); return true;
            case U'Y': field_history(tab, control, false); return true;
            default: return false;
            }
        }
        switch (key.key) {
        case Key::Left:
            if (!key.shift && !selection.collapsed())
                return move(selection.start);
            return move(words ? field_edit::previous_word_start(text, focus)
                    : key.ctrl ? 0
                               : field_edit::previous_character(text, focus));
        case Key::Right:
            if (!key.shift && !selection.collapsed())
                return move(selection.end);
            return move(words ? field_edit::next_word_end(text, focus)
                    : key.ctrl ? text.size()
                               : field_edit::next_character(text, focus));
        case Key::Home: return move(key.ctrl || !textarea ? 0 : field_line_edge(tab, control, focus, false));
        case Key::End: return move(key.ctrl || !textarea ? text.size() : field_line_edge(tab, control, focus, true));
        case Key::Up:
        case Key::Down:
            if (!textarea)
                return move(key.key == Key::Up ? 0 : text.size());
            return move(field_line_move(tab, control, focus, key.key == Key::Up), true);
        case Key::Backspace: {
            if (!selection.collapsed()) {
                field_edit(tab, control, "deleteContentBackward", selection.start, selection.end, {});
                return true;
            }
            std::size_t const from = words ? field_edit::previous_word_start(text, focus) : key.ctrl ? 0 : field_edit::previous_character(text, focus);
            field_edit(tab, control, words || key.ctrl ? "deleteWordBackward" : "deleteContentBackward", from, focus, {});
            return true;
        }
        case Key::Delete: {
            if (!selection.collapsed()) {
                field_edit(tab, control, "deleteContentForward", selection.start, selection.end, {});
                return true;
            }
            std::size_t const to = words ? field_edit::next_word_end(text, focus) : key.ctrl ? text.size() : field_edit::next_character(text, focus);
            field_edit(tab, control, words || key.ctrl ? "deleteWordForward" : "deleteContentForward", focus, to, {});
            return true;
        }
        case Key::Enter:
            if (!textarea) {
                // Enter commits what was typed, then the form's implicit
                // submission follows.
                commit_text_change(tab);
                return false;
            }
            field_edit(tab, control, "insertLineBreak", selection.start, selection.end, U"\n");
            return true;
        default: return false;
        }
    }

    // Text put into a field by the reader — typed, pasted, dropped: in place
    // of the selection. A single-line field takes line breaks as spaces, as
    // a paste into one does in every engine.
    bool field_insert(Tab& tab, dom::Element const& control, std::u32string text, std::string_view input_type)
    {
        if (layout::control_kind(control) != layout::ControlKind::TextArea) {
            std::u32string flat;
            for (std::size_t i = 0; i < text.size(); ++i) {
                if (text[i] == U'\r' && i + 1 < text.size() && text[i + 1] == U'\n')
                    continue;
                flat += text[i] == U'\n' || text[i] == U'\r' ? U' ' : text[i];
            }
            text = std::move(flat);
        } else {
            std::erase(text, U'\r');
        }
        dom::forms::TextSelection const selection = field_selection(tab, control);
        return field_edit(tab, control, input_type, selection.start, selection.end, std::move(text));
    }

    // A field's selected text — not a password's: what Ctrl+C and Ctrl+X take.
    std::optional<std::string> selected_in_control(Tab& tab)
    {
        if (!tab.controls.focused)
            return std::nullopt;
        dom::Element const& control = *tab.controls.focused;
        layout::ControlKind const kind = layout::control_kind(control);
        if (!layout::is_text_kind(kind) || kind == layout::ControlKind::Password)
            return std::nullopt;
        dom::forms::TextSelection const selection = field_selection(tab, control);
        if (selection.collapsed())
            return std::nullopt;
        std::u32string const text = field_text(tab, control);
        return utf8_of(text.substr(selection.start, selection.end - selection.start));
    }

    // A field's selected text: copied, then taken out (deleteByCut).
    void cut_in_control()
    {
        Tab* const tab = tab_with_focused_control();
        if (!tab || tab->controls.focused->has_attribute("readonly"))
            return;
        if (page_took_clipboard(*tab, "cut"))
            return;
        std::optional<std::string> const value = selected_in_control(*tab);
        if (!value || value->empty())
            return;
        write_clipboard(*value);
        dom::Element const& control = *tab->controls.focused;
        dom::forms::TextSelection const selection = field_selection(*tab, control);
        field_edit(*tab, control, "deleteByCut", selection.start, selection.end, {});
    }

    // A press in a text control (the first button): the focus, and the caret
    // where the pointer is — with Shift the selection taken to it; a second
    // press in a short while selects the word there, a third the line (a
    // textarea's) or all of it. A drag then takes the selection along until
    // the release.
    bool press_in_text_control(Tab& tab, int x, int y, bool shift)
    {
        dom::Element const* const control = control_at(x, y);
        if (!control || !layout::is_text_kind(layout::control_kind(*control)) || control->has_attribute("disabled"))
            return false;
        auto const now = std::chrono::steady_clock::now();
        int const slop = static_cast<int>(std::lround(4 * scale));
        bool const again = field_press && field_press->control == control && now - field_press->at < std::chrono::milliseconds(500)
            && std::abs(x - field_press->x) <= slop && std::abs(y - field_press->y) <= slop;
        int const count = again ? std::min(field_press->count + 1, 3) : 1;
        field_press = FieldPress { control, now, x, y, count };
        if (tab.controls.focused != control) {
            focus_control(tab, control, false);
            spell_check_control(tab, *control);
            relayout(tab);
        }
        std::u32string const text = field_text(tab, *control);
        std::size_t const at = field_index_at(tab, *control, x, y).value_or(text.size());
        bool const password = layout::control_kind(*control) == layout::ControlKind::Password;
        std::pair<std::size_t, std::size_t> unit { at, at };
        if (count == 2)
            unit = password ? std::make_pair(std::size_t { 0 }, text.size()) : field_edit::word_at(text, at);
        else if (count == 3)
            unit = layout::control_kind(*control) == layout::ControlKind::TextArea ? field_edit::line_at(text, at)
                                                                                   : std::make_pair(std::size_t { 0 }, text.size());
        dom::forms::TextSelection selection;
        if (shift && count == 1) {
            selection = field_edit::moved(field_selection(tab, *control), at, true);
        } else {
            selection.start = unit.first;
            selection.end = unit.second;
        }
        field_drag = FieldDrag { control, unit.first, unit.second, count, shift ? field_selection(tab, *control).anchor() : unit.first };
        if (shift && count == 1)
            field_drag->anchor = selection.anchor();
        set_field_selection(tab, *control, selection, false);
        return true;
    }

    // The pointer moved with the button held after a press in a field: the
    // selection from where it began to where the pointer is, by the unit the
    // press chose (letters, words, lines).
    void drag_in_text_control(Tab& tab, int x, int y)
    {
        dom::Element const& control = *field_drag->control;
        if (tab.controls.focused != &control)
            return;
        std::optional<std::size_t> const at = field_index_at(tab, control, x, y);
        if (!at)
            return;
        std::u32string const text = field_text(tab, control);
        std::size_t to = *at;
        std::size_t anchor = field_drag->anchor;
        if (field_drag->count >= 2) {
            std::pair<std::size_t, std::size_t> const unit = field_drag->count == 2 ? field_edit::word_at(text, *at) : field_edit::line_at(text, *at);
            if (*at < field_drag->start) {
                to = unit.first;
                anchor = field_drag->end;
            } else {
                to = std::max(unit.second, field_drag->end);
                anchor = field_drag->start;
            }
        }
        dom::forms::TextSelection selection;
        selection.start = std::min(anchor, to);
        selection.end = std::max(anchor, to);
        selection.direction = to < anchor ? dom::forms::TextSelection::Direction::Backward : dom::forms::TextSelection::Direction::Forward;
        set_field_selection(tab, control, selection, false);
    }

    // The release after a press in a field: select told, now the selection
    // is made.
    void end_text_control_drag(Tab& tab)
    {
        dom::Element const* const control = field_drag->control;
        field_drag.reset();
        if (tab.controls.focused != control || !tab.realm)
            return;
        if (!field_selection(tab, *control).collapsed()) {
            script_started = std::chrono::steady_clock::now();
            realm_for(tab, *control)->text_control_selection_changed(const_cast<dom::Element&>(*control), true);
        }
    }

    void blur_control()
    {
        Tab* const tab = active_tab();
        if (!tab || !tab->controls.focused)
            return;
        focus_control(*tab, nullptr, false);
        relayout(*tab);
        dirty.mark();
    }

    // Checks a radio button and clears the rest of its group: the same
    // name within the same form.
    void check_radio(Tab& tab, dom::Element const& radio)
    {
        dom::Attr const* const name = radio.find_attribute("name");
        dom::Element const* const form = form_owner(radio, *tab.document);
        for (dom::Element const* const other : focusable_controls(*tab.document)) {
            if (layout::control_kind(*other) != layout::ControlKind::Radio)
                continue;
            dom::Attr const* const other_name = other->find_attribute("name");
            bool const same_group = name && other_name && other_name->value == name->value
                && form_owner(*other, *tab.document) == form;
            if (other == &radio || same_group) {
                state_of(tab, *other).checked = other == &radio;
                restyle_control(*other);
            }
        }
    }

    // Submits the form a control belongs to — the control itself as the
    // submitter when it is a submit button, else the form's first one.
    void submit(Tab& tab, dom::Element const& control)
    {
        HistoryEntry const* const entry = tab.current();
        // The control's own document: a frame's, when it is in one.
        dom::Document const& document = control.document();
        dom::Element const* const form = form_owner(control, document);
        if (!form || !entry)
            return;
        dom::Element const* const submitter
            = layout::control_kind(control) == layout::ControlKind::Submit ? &control
                                                                            : default_submitter(*form);
        FrameView const* const view = view_of(tab, frame_holding_in(tab.frames, document));
        // The page has its say first: an invalid form is not submitted (its
        // invalid events fired), and a submit listener may cancel it (HTML
        // §4.10.21.3) — the form a script submits itself goes through
        // hooks.submit_form instead.
        bindings::Realm* const realm = view ? view->realm : tab.realm.get();
        if (realm && !realm->submit_requested(const_cast<dom::Element&>(*form), const_cast<dom::Element*>(submitter))) {
            ensure_fresh(tab);
            dirty.mark();
            return;
        }
        if (tab.current() != entry || !tab.document)
            return; // a listener navigated away
        submit_form(tab, *form, submitter, view, *entry);
    }

    // A form goes where it says: a GET to its action with the data set as
    // the query, a POST to its action with the data set as the body — a
    // navigation of the tab with that body, the submitting document's origin
    // along with it. The page's policy is asked first. A form that posts
    // from inside a frame is not written yet, and says so.
    void submit_form(Tab& tab, dom::Element const& form, dom::Element const* submitter, FrameView const* view,
        HistoryEntry const& entry)
    {
        net::Url const& document_url = view ? view->realm->url() : entry.final_url;
        std::optional<FormSubmission> submission = form_submission(form, submitter, &tab.controls, document_url);
        if (!submission) {
            tab.status = "This form names a dialog, or an address that is none";
            dirty.mark();
            return;
        }
        if (!submission_allowed(tab, submission->url))
            return;
        // A body goes to a web address only: a form that posts to anything
        // else — a data: address, a file — goes there as a link would, its
        // data left behind.
        bool const to_the_web = submission->url.scheme == "http" || submission->url.scheme == "https";
        if (!submission->post || !to_the_web) {
            navigate_document(tab, form.document(), submission->url);
            return;
        }
        if (view) {
            tab.status = "A form that posts from inside a frame is not written yet";
            dirty.mark();
            return;
        }
        std::string const origin = document_url.scheme == "http" || document_url.scheme == "https"
            ? document_url.serialize_origin()
            : std::string("null");
        queue(index_of(tab), submission->url, Mode::Push, false,
            PostedForm { std::move(submission->content_type), std::move(submission->body), origin });
    }

    // The page's policy's say on a form submission: a sandbox without
    // allow-forms submits nothing, and form-action judges the target.
    bool submission_allowed(Tab& tab, net::Url const& target)
    {
        if (!tab.policy)
            return true;
        if (!tab.policy->sandbox_allows_forms()) {
            tab.status = "This page's policy sandboxes it without forms";
            dirty.mark();
            return false;
        }
        if (tab.policy->form_action_refusal(target)) {
            tab.status = "This form's target is refused by the page's Content Security Policy";
            dirty.mark();
            return false;
        }
        return true;
    }

    // A click on a control: focus for every kind, a toggle for a box, a
    // submission for a submit button.
    // A check box or radio button set ahead of its click event, with what
    // it takes to set it back: the box's state, or the button of the group
    // that was on (none when none was).
    struct PreActivation {
        dom::Element const* control = nullptr;
        bool was_checked = false;
        dom::Element const* was_on = nullptr; // radio: the group's checked button before
        bool changed = false;
    };

    std::optional<PreActivation> pre_activate(Tab& tab, dom::Element const& control)
    {
        using layout::ControlKind;
        ControlKind const kind = layout::control_kind(control);
        if ((kind != ControlKind::Checkbox && kind != ControlKind::Radio) || control.has_attribute("disabled"))
            return std::nullopt;
        PreActivation pre;
        pre.control = &control;
        pre.was_checked = layout::control_checked(control, &tab.controls);
        if (kind == ControlKind::Checkbox) {
            state_of(tab, control).checked = !pre.was_checked;
            restyle_control(control);
            pre.changed = true;
        } else {
            pre.was_on = checked_in_radio_group(tab, control);
            pre.changed = !pre.was_checked;
            check_radio(tab, control);
        }
        return pre;
    }

    void undo_pre_activation(Tab& tab, PreActivation const& pre)
    {
        if (!pre.control || !tab.document || !holds_element(*tab.document, pre.control))
            return;
        if (layout::control_kind(*pre.control) == layout::ControlKind::Checkbox) {
            state_of(tab, *pre.control).checked = pre.was_checked;
            restyle_control(*pre.control);
        } else if (pre.was_on) {
            check_radio(tab, *pre.was_on);
        } else {
            state_of(tab, *pre.control).checked = false;
            restyle_control(*pre.control);
        }
        relayout(tab);
        dirty.mark();
    }

    // The click stood: the control takes focus and, where its state
    // changed, the page hears input and change.
    void finish_pre_activation(Tab& tab, PreActivation const& pre)
    {
        if (!pre.control || !tab.document || !holds_element(*tab.document, pre.control))
            return;
        focus_control(tab, pre.control, false);
        relayout(tab);
        dirty.mark();
        if (pre.changed)
            fire_input_and_change(tab, *pre.control);
    }

    void fire_input_and_change(Tab& tab, dom::Element const& control)
    {
        bindings::Realm* const realm = realm_for(tab, control);
        if (!realm)
            return;
        auto* const target = const_cast<dom::Element*>(&control);
        realm->dispatch_event(target, "input", bindings::Realm::EventInit { true, false, true });
        realm->dispatch_event(target, "change", bindings::Realm::EventInit { true, false, false });
        ensure_fresh(tab);
    }

    dom::Element const* checked_in_radio_group(Tab& tab, dom::Element const& radio)
    {
        dom::Attr const* const name = radio.find_attribute("name");
        dom::Element const* const form = form_owner(radio, *tab.document);
        for (dom::Element const* const other : focusable_controls(*tab.document)) {
            if (layout::control_kind(*other) != layout::ControlKind::Radio)
                continue;
            dom::Attr const* const other_name = other->find_attribute("name");
            bool const same_group = other == &radio
                || (name && other_name && other_name->value == name->value && form_owner(*other, *tab.document) == form);
            if (same_group && layout::control_checked(*other, &tab.controls))
                return other;
        }
        return nullptr;
    }

    void activate_control(dom::Element const& control)
    {
        Tab* const tab = active_tab();
        if (!tab || !tab->document || control.has_attribute("disabled"))
            return;
        using layout::ControlKind;
        // A text control's caret was put where it was pressed.
        focus_control(*tab, &control, false);
        switch (layout::control_kind(control)) {
        case ControlKind::Checkbox:
        case ControlKind::Radio:
            // Set ahead of the click (pre_activate), as a press does; from
            // elsewhere, set here, and the page told.
            if (std::optional<PreActivation> const pre = pre_activate(*tab, control); pre && pre->changed)
                fire_input_and_change(*tab, control);
            break;
        case ControlKind::Submit:
            submit(*tab, control);
            break;
        case ControlKind::File:
            choose_files(*tab, control);
            break;
        default:
            break;
        }
        relayout(*tab);
        dirty.mark();
    }

    // --- Keyboard focus (HTML §6.6) ---------------------------------------------

    // The style an element of the tab was given: its document's, the
    // page's or a live frame's; null for one that has none.
    css::ComputedStyle const* style_in_tab(Tab& tab, dom::Element const& element)
    {
        css::StyleMap const* styles = &tab.styles;
        if (&element.document() != tab.document.get()) {
            FrameView* const view = view_of(tab, frame_holding_in(tab.frames, element.document()));
            if (!view)
                return nullptr;
            styles = &view->styles;
        }
        auto const it = styles->find(&element);
        return it == styles->end() ? nullptr : &it->second;
    }

    // The boxes a reader can scroll: a scroll container with a scrollbar's
    // way to what it hides (overflow auto or scroll on an axis it overflows),
    // the root and the body aside, whose scrolling is the page's.
    static void collect_scrollable(layout::Fragment const& fragment, std::unordered_set<dom::Element const*>& out)
    {
        if (fragment.element && fragment.style && !fragment.element->is_html("html") && !fragment.element->is_html("body")) {
            css::ComputedStyle const& s = *fragment.style;
            auto const reachable = [](css::Overflow overflow) {
                return overflow == css::Overflow::Auto || overflow == css::Overflow::Scroll;
            };
            if ((fragment.scroll_range_y > 0 && reachable(s.overflow_y)) || (fragment.scroll_range_x > 0 && reachable(s.overflow_x)))
                out.insert(fragment.element);
        }
        for (layout::Fragment const& child : fragment.children)
            collect_scrollable(child, out);
    }
    static void collect_scrollable_frames(DrawnFrames const& frames, std::unordered_set<dom::Element const*>& out)
    {
        for (auto const& [element, drawn] : frames) {
            if (!drawn.view)
                continue;
            collect_scrollable(drawn.view->layout.root, out);
            collect_scrollable_frames(drawn.view->frames, out);
        }
    }

    // What the focus rules (dom::focus) ask of a tab: each element's style,
    // the boxes that scroll, the documents of its live frames. The tab is
    // laid out as it stands first. The environment holds the tab and is
    // used before the tab changes.
    dom::focus::Environment focus_environment(Tab& tab)
    {
        ensure_fresh(tab);
        auto scrollable = std::make_shared<std::unordered_set<dom::Element const*>>();
        collect_scrollable(tab.layout.root, *scrollable);
        collect_scrollable_frames(tab.frames, *scrollable);
        dom::focus::Environment env;
        env.facts = [this, &tab, scrollable](dom::Element const& element) {
            dom::focus::ElementFacts facts;
            css::ComputedStyle const* const style = style_in_tab(tab, element);
            if (!style) {
                // Never styled: in no document of the tab that is drawn.
                facts.display_none = true;
                return facts;
            }
            facts.display_none = style->display == css::Display::None;
            facts.display_contents = style->display == css::Display::Contents;
            facts.visible = style->visibility == css::Visibility::Visible;
            facts.inert = style->inert;
            facts.scrollable = scrollable->contains(&element);
            // A document in design mode: its realm says its body is the host.
            if (element.is_html("body") || element.is_html("html")) {
                if (bindings::Realm* const realm = realm_for(tab, element))
                    facts.editing_host = realm->editing_host(const_cast<dom::Element&>(element)) == &element;
            }
            return facts;
        };
        env.content_document = [&tab](dom::Element const& container) -> dom::Document const* {
            FrameView const* const view = view_of(tab, &container);
            return view ? view->document : nullptr;
        };
        env.container_of = [&tab](dom::Document const& document) { return frame_holding_in(tab.frames, document); };
        return env;
    }

    // Whether a node is still in the tab: in its document, a shadow tree of
    // it, or a live frame's document.
    static bool tab_holds_node(Tab const& tab, dom::Node const* wanted)
    {
        auto const in = [wanted](dom::Node const& root) {
            bool found = false;
            dom::for_each_shadow_including(root, [&](dom::Node const& node) {
                if (&node == wanted)
                    found = true;
            });
            return found;
        };
        if (!wanted || !tab.document)
            return false;
        if (in(*tab.document))
            return true;
        auto const in_frames = [&](auto const& self, DrawnFrames const& frames) -> bool {
            for (auto const& [element, drawn] : frames) {
                if (drawn.view && drawn.view->document && (in(*drawn.view->document) || self(self, drawn.view->frames)))
                    return true;
            }
            return false;
        };
        return in_frames(in_frames, tab.frames);
    }

    // The tab's document has been replaced, and the one before it freed with
    // its frames' documents: the places the tab remembered in them are
    // dropped, so that none outlives the nodes it named. (A selection is
    // dropped by every layout; here it goes before the new document's
    // frames open.)
    void forget_page(Tab& tab)
    {
        tab.focus_start = nullptr;
        tab.focus_frame = nullptr;
        tab.scroller_frame = nullptr;
        tab.editor_misspelled.clear();
        tab.editor_spelled_host = nullptr;
        tab.selection.reset();
        tab.selection_frame = nullptr;
        tab.selection_view.reset();
    }

    // A frame of the tab is closing, and these documents with it; they are
    // alive for this call and freed after it, so everything the tab keeps
    // into them is let go here and nothing reads a freed document later.
    // The focus that was inside falls to the viewport, each container up
    // the chain no longer its document's focused element, and Tab goes on
    // from the frame's container (HTML §6.6.3: the starting point moves up
    // when its node is removed). A view drawn from one of the documents
    // leaves the frames drawn, so no lookup finds it.
    void forget_documents(Tab& tab, dom::Element const& container, std::vector<dom::Document const*> const& gone)
    {
        auto const closing = [&gone](dom::Document const* document) {
            return std::find(gone.begin(), gone.end(), document) != gone.end();
        };
        auto const going = [&closing](dom::Node const* node) { return node && closing(&node->document()); };
        if (going(tab.focus_start))
            tab.focus_start = nullptr;
        if (going(tab.controls.focused)) {
            for (dom::Element const* at = frame_holding_in(tab.frames, tab.controls.focused->document()); at;
                 at = frame_holding_in(tab.frames, at->document())) {
                if (!going(at))
                    at->document().set_focused(nullptr, false);
            }
            tab.controls.focused = nullptr;
            if (!going(&container))
                tab.focus_start = &container;
        }
        if (going(tab.controls.edited)) {
            tab.controls.edited = nullptr;
            tab.controls.value_before_edits.clear();
        }
        if (going(tab.controls.preedit_owner)) {
            tab.controls.preedit_owner = nullptr;
            tab.controls.preedit.clear();
        }
        std::erase_if(tab.controls.states, [&going](auto const& entry) { return going(entry.first); });
        if (going(tab.scroller))
            tab.scroller = nullptr;
        if (going(tab.inspected))
            tab.inspected = nullptr;
        if (going(tab.focus_frame))
            tab.focus_frame = nullptr;
        if (going(tab.scroller_frame))
            tab.scroller_frame = nullptr;
        if (going(tab.editor_spelled_host)) {
            tab.editor_misspelled.clear();
            tab.editor_spelled_host = nullptr;
        }
        // A selection in a frame indexes its view's runs.
        if (tab.selection_frame) {
            std::shared_ptr<FrameView> const view = tab.selection_view.lock();
            if (going(tab.selection_frame) || (view && closing(view->document))) {
                tab.selection.reset();
                tab.selection_frame = nullptr;
                tab.selection_view.reset();
                selecting = false;
                dirty.mark();
            }
        }
        auto const detach = [&](auto const& self, DrawnFrames& frames) -> void {
            for (auto& [element, drawn] : frames) {
                if (!drawn.view)
                    continue;
                if (closing(drawn.view->document)) {
                    tab.closed_views.push_back(std::move(drawn.view));
                    drawn.view.reset();
                    drawn.stale = true;
                } else {
                    self(self, drawn.view->frames);
                }
            }
        };
        detach(detach, tab.frames);
    }

    // Where Tab goes on from: the starting point while it is in the page
    // (set after the focus last moved: a move to a fragment leaves the
    // focused link behind), else the focused element, else the page's edge.
    dom::Node const* focus_origin(Tab& tab)
    {
        if (tab.focus_start && !tab_holds_node(tab, tab.focus_start))
            tab.focus_start = nullptr;
        return tab.focus_start ? tab.focus_start : tab.controls.focused;
    }

    // Tab and Shift+Tab (HTML §6.6.5): the next stop of the page's order,
    // into and out of its frames; past its last (first) the focus leaves
    // the page for the toolbar.
    void sequential_focus(Tab& tab, bool backward)
    {
        if (!tab.document) {
            leave_page(tab, backward);
            return;
        }
        dom::focus::Environment const env = focus_environment(tab);
        dom::Element const* const next = dom::focus::sequential_next(*tab.document, focus_origin(tab), backward, env);
        if (!next) {
            leave_page(tab, backward);
            return;
        }
        focus_by_keyboard(tab, *next);
    }

    // The focus put on an element from the keyboard: shown (:focus-visible),
    // brought into view, a text control's whole value selected as in every
    // engine.
    void focus_by_keyboard(Tab& tab, dom::Element const& element)
    {
        tab.focus_start = nullptr;
        focus_control(tab, &element, true);
        if (tab.controls.focused != &element)
            return; // a listener moved the focus on
        if (layout::is_control(element) && layout::is_text_kind(layout::control_kind(element))) {
            spell_check_control(tab, element);
            select_all_in_control(tab);
        }
        relayout(tab);
        reveal_element(tab, element);
        dirty.mark();
    }

    // Scrolls what it takes to show an element: the boxes that scroll around
    // it, its frame's document down the frame, the page — each the least
    // that brings the element's box in, to the nearest edge.
    void reveal_element(Tab& tab, dom::Element const& element)
    {
        dom::Element const* const container = frame_holding_in(tab.frames, element.document());
        std::vector<FrameStep> const chain = frames_to(tab, container);
        if (container && chain.empty())
            return;
        layout::Fragment const& root = chain.empty() ? tab.layout.root : chain.back().view->layout.root;
        layout::Fragment const* const box = fragment_for(root, &element);
        if (!box)
            return;
        if (chain.empty()) {
            std::vector<layout::Fragment const*> scrollers;
            if (scroll_chain(tab.layout.root, box, nullptr, scrollers) && !scrollers.empty()) {
                reveal_within_boxes(tab, scrollers, [box] {
                    return Rect { static_cast<int>(box->x), static_cast<int>(box->y), static_cast<int>(box->width) + 1,
                        static_cast<int>(box->height) + 1 };
                });
            }
        }
        // Down the frame, then the frame's box on the page.
        float top = box->y;
        float bottom = box->y + box->height;
        if (!chain.empty()) {
            FrameView& view = *chain.back().view;
            int want = view.scroll_y;
            if (top < static_cast<float>(want))
                want = static_cast<int>(top);
            else if (bottom > static_cast<float>(want + view.height))
                want = static_cast<int>(std::ceil(bottom)) - view.height;
            scroll_frame_to(tab, chain, want);
            auto const [ox, oy] = origin_of(chain);
            top = box->y + oy;
            bottom = box->y + box->height + oy;
        }
        int const viewport = layout_chrome().content.height;
        if (top < static_cast<float>(tab.scroll_y))
            set_scroll(tab, static_cast<int>(top));
        else if (bottom > static_cast<float>(tab.scroll_y + viewport))
            set_scroll(tab, std::min(static_cast<int>(top), static_cast<int>(std::ceil(bottom)) - viewport));
    }

    // The focus goes from the page to the toolbar: the page's element lets
    // go of it, and the shell's first (last) stop takes it — the shell's
    // own, or the one an engine's page is a tab of.
    void leave_page(Tab& tab, bool backward)
    {
        if (tab.controls.focused)
            focus_control(tab, nullptr, false);
        tab.focus_start = nullptr;
        relayout(tab);
        dirty.mark();
        if (engine_self) {
            ask_shell([backward](Impl& shell, std::size_t) { shell.focus_chrome_edge(backward); });
            return;
        }
        focus_chrome_edge(backward);
    }

    // The page takes the focus from the toolbar: its first stop (last,
    // going back); a page with none keeps the focus itself, so its keys
    // scroll it and the next Tab comes back to the toolbar.
    void enter_page_focus(bool backward)
    {
        Tab* const tab = active_tab();
        if (!tab || !tab->document)
            return;
        tab->focus_start = nullptr;
        dom::focus::Environment const env = focus_environment(*tab);
        if (dom::Element const* const first = dom::focus::sequential_next(*tab->document, nullptr, backward, env))
            focus_by_keyboard(*tab, *first);
        dirty.mark();
    }

    // The toolbar's stops in the order they stand, those that do something
    // now: back and forward with somewhere to go, reload with a page, the
    // address bar, the star and the reader's button where they apply, the
    // menu.
    std::vector<ChromeStop> chrome_stops()
    {
        Tab const* const tab = active_tab();
        std::vector<ChromeStop> stops;
        if (can_go(-1))
            stops.push_back(ChromeStop::Back);
        if (can_go(+1))
            stops.push_back(ChromeStop::Forward);
        if (tab && tab->current())
            stops.push_back(ChromeStop::Reload);
        stops.push_back(ChromeStop::Address);
        if (can_bookmark_page())
            stops.push_back(ChromeStop::Star);
        if (reader_available())
            stops.push_back(ChromeStop::Reader);
        stops.push_back(ChromeStop::Menu);
        return stops;
    }

    void set_chrome_stop(ChromeStop stop)
    {
        question_focus.reset();
        find_focus = false;
        if (stop == ChromeStop::Address) {
            chrome_focus.reset();
            focus_address(true);
        } else {
            blur_address();
            chrome_focus = stop;
        }
        dirty.mark();
    }

    void focus_chrome_edge(bool backward)
    {
        std::vector<ChromeStop> const stops = chrome_stops();
        set_chrome_stop(backward ? stops.back() : stops.front());
    }

    // Tab among the toolbar's stops; past either end, into the page.
    void chrome_tab(bool backward)
    {
        std::vector<ChromeStop> const stops = chrome_stops();
        std::optional<ChromeStop> const at = address_focus ? std::optional<ChromeStop>(ChromeStop::Address) : chrome_focus;
        auto const it = at ? std::find(stops.begin(), stops.end(), *at) : stops.end();
        if (it == stops.end()) {
            focus_chrome_edge(backward);
            return;
        }
        std::size_t const index = static_cast<std::size_t>(it - stops.begin());
        if (backward ? index == 0 : index + 1 == stops.size()) {
            chrome_focus.reset();
            blur_address();
            if (pages_in_engines)
                ask_front([backward](Browser& shell) { shell.m_impl->enter_page_focus(backward); });
            else
                enter_page_focus(backward);
            dirty.mark();
            return;
        }
        set_chrome_stop(stops[backward ? index - 1 : index + 1]);
    }

    // A key while a toolbar button has the keyboard: Tab moves on, the
    // arrows move along the toolbar, Enter and Space press the button,
    // Escape gives the focus back to the page. True when it was taken.
    bool chrome_key(KeyEvent const& key)
    {
        if (!chrome_focus || key.ctrl || key.alt)
            return false;
        ChromeStop const stop = *chrome_focus;
        switch (key.key) {
        case Key::Tab: chrome_tab(key.shift); return true;
        case Key::Left:
        case Key::Right: {
            std::vector<ChromeStop> const stops = chrome_stops();
            auto const it = std::find(stops.begin(), stops.end(), stop);
            if (it == stops.end())
                return true;
            std::size_t const index = static_cast<std::size_t>(it - stops.begin());
            if (key.key == Key::Left && index > 0)
                set_chrome_stop(stops[index - 1]);
            else if (key.key == Key::Right && index + 1 < stops.size())
                set_chrome_stop(stops[index + 1]);
            return true;
        }
        case Key::Escape:
            chrome_focus.reset();
            dirty.mark();
            return true;
        case Key::Enter:
        case Key::Space:
            switch (stop) {
            case ChromeStop::Back: go(-1); break;
            case ChromeStop::Forward: go(+1); break;
            case ChromeStop::Reload: reload(); break;
            case ChromeStop::Star: bookmark_page(); break;
            case ChromeStop::Reader: toggle_reader(); break;
            case ChromeStop::Menu: open_main_menu(); break;
            case ChromeStop::Address: break;
            }
            // A button whose press leaves it with nothing to do (back at
            // the first page) lets go of the keyboard to its neighbor.
            if (chrome_focus) {
                std::vector<ChromeStop> const stops = chrome_stops();
                if (std::find(stops.begin(), stops.end(), *chrome_focus) == stops.end())
                    focus_chrome_edge(false);
            }
            dirty.mark();
            return true;
        default: return true; // the toolbar's keys are its own
        }
    }

    Rect chrome_stop_rect(ChromeLayout const& c, ChromeStop stop) const
    {
        switch (stop) {
        case ChromeStop::Back: return c.back_button;
        case ChromeStop::Forward: return c.forward_button;
        case ChromeStop::Reload: return c.reload_button;
        case ChromeStop::Address: return c.address;
        case ChromeStop::Star: return c.star_button;
        case ChromeStop::Reader: return c.reader_button;
        case ChromeStop::Menu: return c.menu_button;
        }
        return {};
    }

    // A press on the page's content that is no control (HTML §6.6.4 "click
    // focusable", run on mousedown as browsers do): the nearest focusable
    // area around what was pressed takes the focus, not shown; a press on
    // content none holds takes the focus away, and is where Tab goes on
    // from (the sequential focus navigation starting point).
    void press_focus(int x, int y)
    {
        Tab* const tab = active_tab();
        if (!tab || !tab->document)
            return;
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        std::vector<FrameStep> const chain = point ? frames_at(*tab, point->first, point->second) : std::vector<FrameStep> {};
        dom::Element const* const target = !point ? nullptr
            : chain.empty() ? target_at(tab->layout.root, point->first, point->second, tab->styles)
                            : target_at(chain.back().view->layout.root, chain.back().x, chain.back().y, chain.back().view->styles);
        dom::Element const* focus_to = nullptr;
        if (target) {
            dom::focus::Environment const env = focus_environment(*tab);
            focus_to = dom::focus::click_focus_target(*target, env);
            // Inside a host that delegates the focus, a press on what takes
            // none leaves it where it is in that tree.
            if (focus_to && tab->controls.focused && focus_to != tab->controls.focused) {
                for (dom::Node const* at = target; at; at = dom::flat_parent(*at)) {
                    if (!at->is_element())
                        continue;
                    dom::ShadowRoot const* const shadow = static_cast<dom::Element const*>(at)->shadow_root();
                    if (shadow && shadow->delegates_focus && &tab->controls.focused->root() == shadow) {
                        focus_to = tab->controls.focused;
                        break;
                    }
                }
            }
        }
        if (!focus_to) {
            blur_control();
            tab->focus_start = target;
            return;
        }
        tab->focus_start = nullptr;
        if (focus_to != tab->controls.focused) {
            focus_control(*tab, focus_to, false);
            relayout(*tab);
        }
        dirty.mark();
    }

    // Enter or Space activating the focused element (Realm::keyboard_click):
    // its click, then what it does. A link is followed as a click on it is,
    // by the shell: where its target says, and with Ctrl or Shift as a click
    // with them — a tab of its own, behind the page with Ctrl, in front with
    // Shift as well (and with Shift alone, which asks for a window: this
    // shell's windows are its tabs).
    void keyboard_activate(Tab& tab, dom::Element const& element, KeyEvent const& key)
    {
        bindings::Realm* const realm = realm_for(tab, element);
        if (!realm)
            return;
        script_started = std::chrono::steady_clock::now();
        auto& target = const_cast<dom::Element&>(element);
        bool const link = (element.is_html("a") || element.is_html("area")) && element.has_attribute("href");
        if (link) {
            bindings::MouseInit init;
            init.ctrl = key.ctrl;
            init.shift = key.shift;
            bool const proceed = realm->dispatch_mouse_event(target, "click", init);
            ensure_fresh(tab);
            dirty.mark();
            if (!proceed || !element.is_connected())
                return;
            net::Url const base = realm->base_url();
            std::optional<net::Url> const url = net::parse_url(element.find_attribute("href")->value, &base);
            if (!url)
                return;
            // (The tabs move as one is opened: `tab` is not used after.)
            if ((key.ctrl || key.shift) && is_navigable_scheme(url->scheme)) {
                if (key.ctrl && !key.shift)
                    open_in_new_tab(*url);
                else
                    open_in_front(*url);
                return;
            }
            dom::Attr const* const link_target = element.find_attribute("target");
            follow_link_to(*url, link_target ? link_target->value : std::string(), frame_holding_in(tab.frames, element.document()));
            return;
        } else {
            realm->keyboard_click(target, key_init_for(key));
            ensure_fresh(tab);
        }
        relayout(tab);
        dirty.mark();
    }

    // A key at a focused element that is no form control: Enter on a link,
    // Enter or Space on a summary activate it; on anything else the page has
    // heard the key and the window's own keys (scrolling) go on.
    bool focused_element_key(Tab& tab, KeyEvent const& key)
    {
        dom::Element const* const focused = tab.controls.focused;
        if (!focused || layout::is_control(*focused) || key.alt || (key.key != Key::Enter && key.key != Key::Space))
            return false;
        if (!bindings::keyboard_activates(*focused, key.key == Key::Enter ? "Enter" : " "))
            return false;
        keyboard_activate(tab, *focused, key);
        return true;
    }

    // The keys scroll the box the focus is in: a focused scrollable region,
    // or the nearest one around the focused element on the page.
    void scroll_where_focused(Tab& tab)
    {
        dom::Element const* const focused = tab.controls.focused;
        if (!focused || &focused->document() != tab.document.get())
            return;
        std::unordered_set<dom::Element const*> scrollable;
        collect_scrollable(tab.layout.root, scrollable);
        for (dom::Node const* at = focused; at; at = dom::flat_parent(*at)) {
            if (at->is_element() && scrollable.contains(static_cast<dom::Element const*>(at))) {
                tab.scroller = static_cast<dom::Element const*>(at);
                tab.scroller_frame = nullptr;
                return;
            }
        }
    }

    // A key while a page control has focus; true when the control took it.
    bool edit_control(KeyEvent const& key)
    {
        Tab* const tab = tab_with_focused_control();
        if (!tab)
            return false;
        using layout::ControlKind;
        dom::Element const& control = *tab->controls.focused;
        // A link, an element with a tabindex, a frame: no control's keys.
        if (!layout::is_control(control))
            return false;
        ControlKind const kind = layout::control_kind(control);
        layout::ControlState& state = state_of(*tab, control);
        bool changed = true;
        if (key.key == Key::Escape) {
            focus_control(*tab, nullptr, false);
        } else if (layout::is_text_kind(kind)) {
            if (key.key == Key::Enter && kind != ControlKind::TextArea) {
                submit(*tab, control);
                return true;
            }
            field_key(*tab, control, key);
            return true; // a focused field keeps every key from the page
        } else {
            switch (kind) {
            case ControlKind::Checkbox:
            case ControlKind::Radio:
            {
                // Space: as a click — the state set ahead of the click event,
                // back if the page cancels it, input and change after.
                auto const click_box = [&](dom::Element const& box) {
                    std::optional<PreActivation> const pre = pre_activate(*tab, box);
                    bindings::Realm* const realm = realm_for(*tab, box);
                    bool proceed = true;
                    if (realm)
                        proceed = realm->dispatch_event(const_cast<dom::Element*>(&box), "click", bindings::Realm::EventInit { true, true, true });
                    if (pre && !proceed)
                        undo_pre_activation(*tab, *pre);
                    else if (pre && pre->changed)
                        fire_input_and_change(*tab, box);
                };
                bool const arrow = key.key == Key::Left || key.key == Key::Right || key.key == Key::Up || key.key == Key::Down;
                if (key.key == Key::Space) {
                    click_box(control);
                } else if (kind == ControlKind::Radio && arrow && !key.ctrl && !key.alt) {
                    // The arrows move along the radio group, round at its
                    // ends, focusing and checking the button they come to —
                    // with its click, as every engine does (HTML §4.10.5.1.15).
                    dom::focus::Environment const env = focus_environment(*tab);
                    std::vector<dom::Element const*> group;
                    dom::forms::each_in_radio_group(control, [&](dom::Element const& member) {
                        if (&member == &control || dom::focus::is_focusable_area(member, env))
                            group.push_back(&member);
                    });
                    auto const at = std::find(group.begin(), group.end(), &control);
                    if (group.size() > 1 && at != group.end()) {
                        std::size_t const index = static_cast<std::size_t>(at - group.begin());
                        bool const back = key.key == Key::Left || key.key == Key::Up;
                        dom::Element const& next = *group[back ? (index + group.size() - 1) % group.size() : (index + 1) % group.size()];
                        focus_by_keyboard(*tab, next);
                        if (tab->controls.focused == &next)
                            click_box(next);
                    }
                } else {
                    changed = false;
                }
                break;
            }
            case ControlKind::Submit:
            case ControlKind::Button:
                // Enter and Space press the button: its click, then what it
                // does (a submission, a reset) unless the page canceled it.
                if ((key.key == Key::Space || key.key == Key::Enter) && !key.alt) {
                    keyboard_activate(*tab, control, key);
                    return true;
                }
                changed = false;
                break;
            case ControlKind::File:
                if (key.key == Key::Space || key.key == Key::Enter) {
                    choose_files(*tab, control);
                    return true;
                }
                changed = false;
                break;
            case ControlKind::Select:
                if (key.key == Key::Up || key.key == Key::Down) {
                    layout::SelectOptions const options
                        = layout::select_options(control, &tab->controls);
                    if (!options.values.empty()) {
                        std::size_t index = options.selected;
                        if (key.key == Key::Up && index > 0)
                            --index;
                        if (key.key == Key::Down && index + 1 < options.values.size())
                            ++index;
                        state.value = options.values[index];
                        restyle_value(*tab, control);
                    }
                } else {
                    changed = false;
                }
                break;
            default:
                changed = false;
                break;
            }
        }
        if (!changed)
            return false;
        relayout(*tab);
        dirty.mark();
        return true;
    }

    // A typed character into the focused text control, in place of its
    // selection (insertText, with beforeinput and input).
    void type_into_control(char32_t code_point)
    {
        Tab* const tab = tab_with_focused_control();
        if (!tab)
            return;
        dom::Element const& control = *tab->controls.focused;
        if (!layout::is_control(control) || !layout::is_text_kind(layout::control_kind(control)) || control.has_attribute("disabled")
            || control.has_attribute("readonly"))
            return;
        field_insert(*tab, control, std::u32string(1, code_point), "insertText");
    }

    void mouse_down(int x, int y, int button, platform::Modifiers const& modifiers)
    {
        if (builtin_chooser) {
            builtin_chooser->layout(layout_chrome().content, chooser_look());
            builtin_chooser->mouse_down(x, y, button, modifiers);
            dirty.mark();
            return;
        }
        // A security key's sheet is modal to its tab: a press on it is its,
        // and one on the page under it is nobody's.
        if (front_key_sheet() && (key_sheet.bounds().contains(x, y) || layout_chrome().content.contains(x, y))) {
            if (button == 1 && key_sheet.bounds().contains(x, y))
                act_on_key_sheet(key_sheet.mouse_down(x, y));
            dirty.mark();
            return;
        }
        // The key settings are modal to the window's content likewise.
        if (key_settings_up() && (key_settings.bounds().contains(x, y) || layout_chrome().content.contains(x, y))) {
            if (button == 1 && key_settings.bounds().contains(x, y))
                key_settings.mouse_down(x, y);
            dirty.mark();
            return;
        }
        update_hover(x, y);
        // A press on a link opens a connection to its origin while the button
        // is still down, as Chromium and Firefox do: the navigation the
        // release starts finds the handshake done or under way.
        if (button == 1 && hover == Hover::Content && hover_link && (hover_link->scheme == "http" || hover_link->scheme == "https")) {
            if (Tab const* const front = active_tab(); front && front->current())
                loader.preconnect(*hover_link, front->current()->final_url, false, front->container);
        }
        note_activation();
        menu_press_button = 0;
        if (Tab const* const front = active_tab(); pages_in_engines && front && front->page_menu_open && hover != Hover::Content) {
            // A press off the page closes the page's menu, and — as with a
            // menu of the shell's — does nothing more, but for a right click.
            ask_front([](Browser& shell) { shell.m_impl->close_menus(); });
            if (button != 3)
                return;
        }
        if (!menus.empty()) {
            // An open menu takes the press: on an item it chooses it, on
            // the menu's own box it does nothing, and anywhere else it
            // closes the menus and does nothing more — but for a right
            // click, which asks for the menu of where it landed.
            if (hover == Hover::MenuRow) {
                choose_menu_item_at(hover_level, hover_index, false);
                return;
            }
            if (hover == Hover::Menu)
                return;
            close_menus();
            if (button != 3)
                return;
        }
        if (button == 3 && pages_in_engines && hover == Hover::Content && !palette_open) {
            // The page's own menu, or what its script makes of the click.
            press_page(x, y, button, modifiers);
            dirty.mark();
            return;
        }
        if (button == 3) {
            open_menu_at(x, y, modifiers.shift);
            if (!menus.empty()) {
                menu_press_button = button;
                menu_press_x = x;
                menu_press_y = y;
            }
            dirty.mark();
            return;
        }
        if (button == 1) {
            // The frame the shell draws: a press in the band along the
            // window's edges resizes it, before anything under the band.
            if (window_controls) {
                if (Browser::WindowRequest const edge = resize_edge_at(x, y); edge != Browser::WindowRequest::None) {
                    window_request = edge;
                    return;
                }
            }
            // A press outside the palette closes it; one on a row runs the row.
            if (palette_open && hover != Hover::Palette && hover != Hover::PaletteRow)
                close_palette();
            pressed = hover; // a toolbar button paints itself held until the button comes up
            if (chrome_focus) {
                chrome_focus.reset(); // the pointer takes the keyboard's place
                dirty.mark();
            }
            if (hover != Hover::PermissionAllow && hover != Hover::PermissionBlock && hover != Hover::PermissionClose)
                question_focus.reset(); // a press elsewhere takes the keyboard with it
            switch (hover) {
            case Hover::Palette: break;
            case Hover::PaletteRow: run_palette_match(palette_first_shown() + hover_index); break;
            case Hover::TabClose: close_tab(hover_index); break;
            case Hover::Tab: select_tab(hover_index); break;
            case Hover::NewTab: new_tab(); break;
            case Hover::Minimize: window_request = Browser::WindowRequest::Minimize; break;
            case Hover::Maximize: window_request = Browser::WindowRequest::ToggleMaximize; break;
            case Hover::WindowClose: window_request = Browser::WindowRequest::Close; break;
            case Hover::DragHandle: window_request = Browser::WindowRequest::Move; break;
            case Hover::Back: go(-1); break;
            case Hover::Forward: go(+1); break;
            case Hover::Reload: reload(); break;
            case Hover::Reader: toggle_reader(); break;
            case Hover::Star: bookmark_page(); break;
            case Hover::Bookmark:
            case Hover::BookmarksOverflow:
                press_bookmark_under(hover, hover_index, modifiers.ctrl ? 2 : 1);
                if (!menus.empty()) {
                    menu_press_button = button;
                    menu_press_x = x;
                    menu_press_y = y;
                }
                break;
            case Hover::BookmarksBar: break;
            case Hover::MenuButton:
                open_main_menu();
                if (!menus.empty()) {
                    menu_press_button = button;
                    menu_press_x = x;
                    menu_press_y = y;
                }
                break;
            case Hover::Menu: // no menu is open here: the block above answered
            case Hover::MenuRow: break;
            case Hover::Address: focus_address(true); break;
            case Hover::FindBox:
                blur_address();
                focus_find(true);
                break;
            case Hover::PermissionAllow: answer_notification_question(active, true); break;
            case Hover::PermissionBlock: answer_notification_question(active, false); break;
            case Hover::PermissionClose: answer_notification_question(active, std::nullopt); break;
            case Hover::PermissionBar: break;
            case Hover::DevtoolsTree:
                if (Tab* const tab = active_tab())
                    inspect_tree_line(*tab, y);
                break;
            case Hover::DevtoolsStyles:
                break;
            case Hover::Content:
                blur_address();
                blur_find();
                if (pages_in_engines) {
                    press_page(x, y, button, modifiers);
                    break;
                }
                // A bar is drawn over the content, so it answers first: a
                // thumb is taken hold of, the track beside it moves a
                // scrollport at a time.
                if (Tab* const tab = active_tab()) {
                    std::optional<std::pair<float, float>> const point = page_point(x, y);
                    std::optional<BarHit> const hit
                        = point ? bar_at(tab->layout.root, point->first, point->second, tab->scrolls)
                                : std::nullopt;
                    if (hit) {
                        tab->scroller = hit->box->element;
                        if (hit->on_thumb)
                            bar_drag = BarDrag { hit->box->element, hit->vertical, hit->grab };
                        else
                            page_bar(*tab, *hit);
                        break;
                    }
                }
                if (devtools_open) {
                    // With the panel open a click inspects instead of navigating.
                    if (Tab* const tab = active_tab())
                        inspect_at(*tab, x, y);
                    break;
                }
                // The page hears the click first — the frame's document, for
                // a click inside a frame — and preventDefault keeps the shell
                // from following a link or toggling a control.
                if (Tab* const tab = active_tab(); tab && tab->document) {
                    std::optional<std::pair<float, float>> const point = page_point(x, y);
                    std::vector<FrameStep> const chain
                        = point ? frames_at(*tab, point->first, point->second) : std::vector<FrameStep> {};
                    FrameView* const view = chain.empty() ? nullptr : chain.back().view;
                    bindings::Realm* const realm = view ? view->realm : tab->realm.get();
                    if (point && realm) {
                        layout::Fragment const& root = view ? view->layout.root : tab->layout.root;
                        float const px = view ? chain.back().x : point->first;
                        float const py = view ? chain.back().y : point->second;
                        if (dom::Element const* const target = target_at(root, px, py, view ? view->styles : tab->styles)) {
                            ChromeLayout const chrome = layout_chrome();
                            bindings::MouseInit init;
                            init.client_x = static_cast<int>(std::lround(
                                to_css_px(view ? px : static_cast<float>(x - chrome.content.x))));
                            init.client_y = static_cast<int>(std::lround(to_css_px(
                                view ? py - static_cast<float>(view->scroll_y) : static_cast<float>(y - chrome.content.y))));
                            init.ctrl = modifiers.ctrl;
                            init.shift = modifiers.shift;
                            init.alt = modifiers.alt;
                            dom::Element& element = const_cast<dom::Element&>(*target);
                            script_started = std::chrono::steady_clock::now();
                            // The press: pointerdown and mousedown now; the
                            // click, and what it does, when the button
                            // comes up (mouse_up → release_on_page).
                            pressed_realm = realm;
                            press_modifiers = modifiers;
                            bool const proceed = realm->pointer_pressed(element, init);
                            ensure_fresh(*tab);
                            dirty.mark();
                            if (!proceed || !tab->document)
                                break;
                            update_hover(x, y); // the page may have changed under the pointer
                            // An element's own controls answer a press the page
                            // left alone; it takes the focus as a click does.
                            if (button == 1 && !view && press_media_controls(*tab, point->first, point->second)) {
                                press_focus(x, y);
                                break;
                            }
                        }
                    }
                }
                // A press that may begin a drag: on a link, a picture or an
                // element made draggable, or in the selection — which then
                // stays selected until the release shows it was a click.
                drag_candidate.reset();
                if (button == 1 && !modifiers.shift) {
                    if (Tab* const tab = active_tab(); tab && tab->document) {
                        drag_candidate = drag_candidate_at(*tab, x, y);
                        if (drag_candidate && drag_candidate->kind == "selection")
                            break;
                    }
                }
                // A press in an editing host puts the caret there — the
                // page's, or one in the frame under the pointer.
                if (Tab* const tab = active_tab(); tab && tab->document) {
                    std::optional<std::pair<float, float>> const point = page_point(x, y);
                    std::vector<FrameStep> const chain = point ? frames_at(*tab, point->first, point->second) : std::vector<FrameStep> {};
                    dom::Element const* const target = !point ? nullptr
                        : chain.empty() ? target_at(tab->layout.root, point->first, point->second, tab->styles)
                                        : target_at(chain.back().view->layout.root, chain.back().x, chain.back().y, chain.back().view->styles);
                    if (target && press_in_editing_host(*tab, *target, x, y, modifiers.shift))
                        break;
                }
                // A press in a text field: the caret there, a word or the
                // line with a second or third, a selection with a drag.
                if (Tab* const tab = active_tab(); tab && tab->document && press_in_text_control(*tab, x, y, modifiers.shift))
                    break;
                // What a press does on its own: the focus leaves a control
                // pressed outside of, and a drag on plain text starts a
                // selection. A control's activation and a link's following
                // wait for the click, at the release.
                if (!control_at(x, y)) {
                    press_focus(x, y);
                    if (!hover_link) {
                        if (Tab* const tab = active_tab())
                            start_selection(*tab, x, y);
                    }
                }
                break;
            case Hover::None: blur_address(); break;
            }
        } else if (button == 2) {
            if (pages_in_engines && hover == Hover::Content) {
                press_page(x, y, button, modifiers);
            } else if (hover == Hover::Content && hover_link) {
                // The middle button: a tab of its own, as Ctrl with a click.
                net::Url const url = *hover_link; // the hover moves with the tabs
                if (modifiers.shift)
                    open_in_front(url);
                else
                    open_in_new_tab(url);
            } else if (hover == Hover::Tab || hover == Hover::TabClose) {
                close_tab(hover_index);
            } else if (hover == Hover::Bookmark) {
                press_bookmark_under(hover, hover_index, 2); // a tab of its own, as a link's is
            }
        }
        dirty.mark();
    }

    // A link the reader sends to a tab of its own — Ctrl or the middle button
    // with the click, the link's menu — stays in the tab's container and
    // opens BEHIND the tab in front, which the reader goes on reading.
    void open_in_new_tab(net::Url const& url)
    {
        Tab const* const from = active_tab();
        open_tab_beside(from ? from->container : std::string(), url, active, false);
    }

    // A link that asks for a tab of its own (target=_blank) opens in front.
    void open_in_front(net::Url const& url)
    {
        Tab const* const from = active_tab();
        open_tab_beside(from ? from->container : std::string(), url, active, true);
    }

    // A tab opened from a tab stands beside it. One that comes to the front
    // stands right beside; one opened behind goes after the tabs the tab in
    // front has already opened since it came to the front, so that three
    // links opened from one page stand in the order they were opened. (Where
    // both browsers put them.)
    void open_tab_beside(std::string const& container, net::Url const& url, std::size_t opener, bool to_front,
        std::shared_ptr<bindings::OpenerLink> link = nullptr)
    {
        if (engine_self) {
            // A tab is the shell's to open, beside the tab whose page asked.
            ask_shell([container, url, to_front, link](Impl& shell, std::size_t tab) {
                shell.open_tab_beside(container, url, tab, to_front, link);
            });
            return;
        }
        if (to_front)
            blur_address();
        Tab tab;
        tab.container = container;
        tab.opener_link = std::move(link);
        tab.history.push_back(blank_entry());
        // The run is the tab in front's: a tab behind it that opens a window
        // neither reads it nor adds to it.
        bool const from_front = !to_front && opener == active;
        std::size_t const run = from_front ? opened_beside : 0;
        // Beside its opener — after the pinned tabs, where the opener is one.
        std::size_t const position
            = std::max(tabs.empty() ? 0 : std::min(opener, tabs.size() - 1) + 1 + run, pinned_count());
        std::size_t const at = insert_tab(position, std::move(tab), to_front);
        if (from_front)
            opened_beside = run + 1;
        render(tabs[at]);
        if (to_front)
            sync_address();
        queue(at, url, Mode::Push);
    }

    // A tab at the strip's end, in front: what the main menu opens.
    void open_tab_in(std::string const& container, net::Url const& url)
    {
        if (engine_self) {
            ask_shell([container, url](Impl& shell, std::size_t) { shell.open_tab_in(container, url); });
            return;
        }
        blur_address();
        add_blank_tab(container);
        queue(active, url, Mode::Push);
    }

    // The reader acted: a page may open a window for the next seconds
    // (HTML §6.4.2's transient activation, at the duration browsers keep).
    static constexpr std::chrono::seconds activation_lasts { 5 };
    void note_activation() { activation_until = std::chrono::steady_clock::now() + activation_lasts; }

    // The keyboard moves whatever the reader last moved by hand, and the
    // page when that box has run out or there is none.
    void scroll_by(int delta)
    {
        Tab* const tab = active_tab();
        if (!tab)
            return;
        if (tab->scroller_frame && scroll_frame_by(*tab, frames_to(*tab, tab->scroller_frame), delta))
            return;
        if (layout::Fragment const* const box = keyboard_scroller(*tab)) {
            if (scroll_box_by(*tab, *box, 0, static_cast<float>(delta)))
                return;
        }
        if (reader_scrolls(tab->layout))
            set_scroll(*tab, tab->scroll_y + delta);
    }

    // Whether the reader's wheel, keys and bar move a document down its
    // viewport: not when the page said `overflow: hidden` or `clip` of it —
    // on its root or its body — which is how a page holds itself still
    // under a dialog. A script's own scrolling does not ask this.
    static bool reader_scrolls(layout::LayoutResult const& page)
    {
        return page.viewport_overflow_y != css::Overflow::Hidden
            && page.viewport_overflow_y != css::Overflow::Clip;
    }

    // Home and End: the far end of whatever the keyboard is moving.
    void scroll_to_end(bool far_end)
    {
        Tab* const tab = active_tab();
        if (!tab)
            return;
        if (tab->scroller_frame) {
            std::vector<FrameStep> const chain = frames_to(*tab, tab->scroller_frame);
            if (!chain.empty() && reader_scrolls(chain.back().view->layout)
                && scroll_frame_to(*tab, chain, far_end ? chain.back().view->max_scroll() : 0))
                return;
        }
        if (layout::Fragment const* const box = keyboard_scroller(*tab)) {
            layout::ScrollOffset const at = layout::scroll_of(*box, &tab->scrolls);
            if (scroll_box_to(*tab, *box,
                    layout::ScrollOffset { at.x, far_end ? box->scroll_range_y : 0.0f }))
                return;
        }
        if (reader_scrolls(tab->layout))
            set_scroll(*tab, far_end ? max_scroll(*tab) : 0);
    }

    // A wheel over the content: the innermost box under the pointer that
    // can take it, else the page. Whatever took it is what the keyboard
    // moves from here.
    void wheel_at(int x, int y, int notches)
    {
        int const delta = -notches * theme.scroll_step;
        if (wheel_to_page(x, y, 0, delta))
            scroll_pixels_at(x, y, delta);
    }

    // The page hears the wheel first, at the element under it, in CSS px; a
    // listener that cancels it keeps the page where it is (UI Events §5.4).
    bool wheel_to_page(int x, int y, int dx, int dy)
    {
        std::optional<PageHit> const hit = page_hit(x, y);
        if (!hit || !hit->element || !hit->realm)
            return true;
        double const per_px = scale > 0 ? static_cast<double>(scale) : 1.0;
        return hit->realm->wheel(*hit->element, hit->init, static_cast<double>(dx) / per_px, static_cast<double>(dy) / per_px);
    }

    // Where the window must not scroll the page ahead of its thread: over a
    // wheel listener that may cancel the wheel, or a box inside the page
    // that would take the wheel itself. Page px, as the boxes lie.
    void wheel_regions(Tab const& tab, std::vector<Rect>& out, bool& everywhere) const
    {
        everywhere = tab.realm && tab.realm->wheel_listening_everywhere();
        std::unordered_set<dom::Element const*> listening;
        if (tab.realm) {
            for (dom::Element const* element : tab.realm->wheel_listening_elements())
                listening.insert(element);
        }
        dom::Element const* const root = tab.layout.root.element;
        std::function<void(layout::Fragment const&)> walk = [&](layout::Fragment const& box) {
            bool const listened = box.element && listening.contains(box.element);
            bool const scrolls = box.element && box.element != root && box.element->parent() != root
                && layout::is_scroll_container(box) && reader_can_scroll(box) && (box.scroll_range_y > 0 || box.scroll_range_x > 0);
            if (listened || scrolls) {
                out.push_back(Rect { static_cast<int>(std::floor(box.x)), static_cast<int>(std::floor(box.y)),
                    static_cast<int>(std::ceil(box.width)) + 1, static_cast<int>(std::ceil(box.height)) + 1 });
            }
            for (layout::Fragment const& child : box.children)
                walk(child);
        };
        walk(tab.layout.root);
        // A frame takes the wheel for its own document.
        for (auto const& [container, drawn] : tab.frames) {
            if (layout::Fragment const* const box = fragment_for(tab.layout.root, container))
                out.push_back(Rect { static_cast<int>(std::floor(box->x)), static_cast<int>(std::floor(box->y)),
                    static_cast<int>(std::ceil(box->width)) + 1, static_cast<int>(std::ceil(box->height)) + 1 });
        }
    }

    // The content under the point moves by `delta` device px, positive
    // bringing what is below into view: the scrolling box under the point
    // takes what it can, else the page.
    void scroll_pixels_at(int x, int y, int delta)
    {
        if (delta == 0)
            return;
        Tab* const tab = active_tab();
        std::optional<std::pair<float, float>> const point = page_point(x, y);
        if (tab && point) {
            // A frame under the point takes the push first — a box inside
            // it, else its document — and passes it to the frame around it,
            // and on to the page, when it has no room left; the keyboard
            // follows whichever frame took it.
            std::vector<FrameStep> chain = frames_at(*tab, point->first, point->second);
            while (!chain.empty()) {
                FrameStep const& step = chain.back();
                layout::Fragment const* const inner = scroller_at(
                    step.view->layout.root, step.x, step.y, static_cast<float>(delta), step.view->scrolls);
                std::optional<layout::ScrollOffset> const push
                    = inner ? wheel_delta(*inner, static_cast<float>(delta), step.view->scrolls) : std::nullopt;
                dom::Element const* const container = step.container;
                if ((inner && push && scroll_frame_box_by(*tab, chain, *inner, push->x, push->y))
                    || scroll_frame_by(*tab, chain, delta)) {
                    tab->scroller = nullptr;
                    tab->scroller_frame = container;
                    return;
                }
                chain.pop_back();
            }
            tab->scroller_frame = nullptr;
            layout::Fragment const* const box = scroller_at(
                tab->layout.root, point->first, point->second, static_cast<float>(delta), tab->scrolls);
            std::optional<layout::ScrollOffset> const step
                = box ? wheel_delta(*box, static_cast<float>(delta), tab->scrolls) : std::nullopt;
            if (box && step) {
                tab->scroller = box->element;
                scroll_box_by(*tab, *box, step->x, step->y);
                return;
            }
            tab->scroller = nullptr;
        }
        scroll_by(delta);
    }

    void key_down(KeyEvent const& key)
    {
        if (builtin_chooser) {
            builtin_chooser->layout(layout_chrome().content, chooser_look());
            builtin_chooser->key(key);
            dirty.mark();
            return;
        }
        // The keys are a security key sheet's while it is up and the reader
        // is not in the address bar, the find bar or the palette.
        if (!address_focus && !find_focus && !palette_open && menus.empty() && front_key_sheet()) {
            KeySheetAction action;
            if (key_sheet.key(key, action)) {
                act_on_key_sheet(action);
                return;
            }
        }
        if (!address_focus && !find_focus && !palette_open && menus.empty() && key_settings_up() && key_settings.key(key)) {
            dirty.mark();
            return;
        }
        // Escape lets go of a drag: nothing is dropped.
        if (drag_op && key.key == Key::Escape && !pages_in_engines) {
            cancel_drag();
            return;
        }
        // A key scrolls, selects and moves through the page as it is laid
        // out for the window as it is now.
        if (Tab* const front = active_tab()) {
            ensure_fresh(*front);
            // A focused element a script took out of the page left the
            // focus to the viewport, and no event said so (HTML's node
            // removing steps): Tab goes on from the page's edge.
            if (front->controls.focused && !front->controls.focused->is_connected())
                front->controls.focused = nullptr;
        }
        clear_preedit();
        note_activation();
        // Esc leaves a page's full screen before the page or the shell sees
        // it: the way out the Fullscreen spec keeps for the reader.
        if (page_fullscreen() && key.key == Key::Escape) {
            leave_fullscreen();
            return;
        }
        // An open menu takes every key.
        if (!menus.empty()) {
            menu_key(key);
            return;
        }
        // And so does a menu of the page's own, or its link hints.
        if (Tab const* const front = active_tab(); pages_in_engines && front && front->page_modal) {
            key_to_page(key);
            return;
        }
        if (hints_active) {
            hint_key(key);
            return;
        }
        if (key.key == Key::F12
            || (key.ctrl && key.shift && key.key == Key::Letter && key.letter == U'I')) {
            toggle_devtools();
            return;
        }
        // The palette takes every key while it is open.
        if (palette_open) {
            edit_palette(key);
            return;
        }
        if (key.ctrl && key.shift && key.key == Key::Letter && key.letter == U'P') {
            open_palette({});
            return;
        }
        // A page's question waiting under the toolbar is answered from the
        // keyboard too: Alt+Shift+A goes to it (Chrome's key for a prompt
        // that waits), and while it is there it has the keys.
        if (Tab const* const front = active_tab(); front && notification_question(*front)) {
            if (key.alt && key.shift && !key.ctrl && key.key == Key::Letter && key.letter == U'A') {
                question_focus = 0;
                address_focus = false;
                find_focus = false;
                dirty.mark();
                return;
            }
            if (question_focus && !key.ctrl) {
                question_key(key);
                return;
            }
        } else {
            question_focus.reset();
        }
        // A toolbar button with the keyboard takes its keys.
        if (chrome_key(key))
            return;
        // The page hears a key meant for it — not the shell's own chords —
        // at the focused control, else the document; preventDefault keeps
        // the shell's handling from running.
        if (pages_in_engines && !key.ctrl && !key.alt && !address_focus && !find_focus) {
            // The page's key: the page hears it, and what it leaves alone
            // its engine acts on — a field typed in, the page moved, a
            // reload.
            key_to_page(key);
            return;
        }
        if ((!key.ctrl || !reserved_chord(key)) && !key.alt && !address_focus && !find_focus) {
            if (Tab* const tab = active_tab(); tab && tab->realm && tab->document) {
                dom::Element const* const target = tab->controls.focused;
                script_started = std::chrono::steady_clock::now();
                bindings::Realm* const realm = target ? realm_for(*tab, *target) : tab->realm.get();
                bool const proceed = realm->dispatch_key_event(const_cast<dom::Element*>(target), "keydown",
                    key_init_for(key));
                ensure_fresh(*tab);
                if (!proceed) {
                    dirty.mark();
                    return;
                }
                if (media_key(*tab, target, key))
                    return;
            }
        }
        // An editing host with the focus takes the keys that edit and move.
        if (!pages_in_engines && !address_focus && !find_focus && !palette_open) {
            if (Tab* const tab = active_tab(); tab && editing_key(*tab, key))
                return;
        }
        if (key.key == Key::Menu || (key.key == Key::F10 && key.shift)) {
            open_menu_by_keyboard();
            return;
        }
        if (key.ctrl && key.shift && key.key == Key::Letter && key.letter == U'Q') {
            window_request = Browser::WindowRequest::Close;
            return;
        }
        if (key.ctrl && key.key == Key::Letter) {
            switch (key.letter) {
            case U'L': focus_address(true); return;
            case U'T':
                if (key.shift)
                    reopen_closed_tab(); // the tab closed last, back where it stood
                else
                    new_tab();
                return;
            case U'U': view_source(); return;
            case U'D': bookmark_page(); return;
            case U'B':
                if (key.shift)
                    toggle_bookmarks_bar();
                else if (pages_in_engines && !address_focus && !find_focus)
                    key_to_page(key);
                return;
            case U'O':
                if (key.shift)
                    open_bookmarks_page();
                return;
            case U'X':
                if (address_focus) {
                    cut_address();
                } else if (pages_in_engines) {
                    key_to_page(key);
                } else {
                    cut_in_control();
                }
                return;
            case U'N':
                if (key.shift)
                    new_tab_in(next_container()); // the container after this tab's, round to the default
                return;
            case U'W': close_tab(active); return;
            case U'R': reload(); return;
            case U'A':
                if (address_focus) {
                    select_all = !address.empty();
                    dirty.mark();
                } else if (pages_in_engines) {
                    key_to_page(key);
                } else if (Tab* const with_control = tab_with_focused_control()) {
                    select_all_in_control(*with_control);
                } else if (Tab* const tab = active_tab()) {
                    select_all_text(*tab);
                }
                return;
            // Ctrl+C and Ctrl+V are keys the page hears too (editors watch
            // them), and Ctrl+Shift+V is a paste of the text alone: a page in
            // an engine of its own gets the key itself.
            case U'C':
            case U'V':
                if (pages_in_engines && !address_focus && !find_focus && !palette_open)
                    key_to_page(key);
                else if (key.letter == U'C')
                    copy_selection();
                else
                    paste();
                return;
            case U'F': open_find(); return;
            case U'9': select_tab(tabs.size() - 1); return;
            default:
                if (key.letter >= U'1' && key.letter <= U'8')
                    select_tab(static_cast<std::size_t>(key.letter - U'1'));
                else if (Tab* const with_control = !pages_in_engines && !address_focus && !find_focus ? tab_with_focused_control() : nullptr;
                         with_control && (key.letter == U'Z' || key.letter == U'Y'))
                    field_key(*with_control, *with_control->controls.focused, key);
                else if (pages_in_engines && !address_focus && !find_focus)
                    key_to_page(key); // none of the window's: the page's (Ctrl+B in an editor)
                return;
            }
        }
        if (key.ctrl && key.key == Key::Tab) {
            if (tabs.size() > 1)
                select_tab(key.shift ? (active + tabs.size() - 1) % tabs.size()
                                     : (active + 1) % tabs.size());
            return;
        }
        if (key.alt && key.key == Key::Left) {
            go(-1);
            return;
        }
        if (key.alt && key.key == Key::Right) {
            go(+1);
            return;
        }
        if (key.key == Key::F5) {
            reload();
            return;
        }
        // Tab: from the address bar along the toolbar, in the page through
        // its order (the page's keydown did not cancel it).
        if (key.key == Key::Tab && !key.ctrl && !key.alt && !find_focus) {
            if (address_focus) {
                chrome_tab(key.shift);
                return;
            }
            if (!pages_in_engines) {
                if (Tab* const tab = active_tab()) {
                    sequential_focus(*tab, key.shift);
                    return;
                }
                focus_chrome_edge(key.shift);
                return;
            }
        }
        if (find_focus) {
            edit_find(key);
            return;
        }
        if (address_focus) {
            edit_address(key);
            return;
        }
        if (pages_in_engines) {
            key_to_page(key); // a chord that is none of the shell's
            return;
        }
        if (edit_control(key))
            return;
        Tab* const tab = active_tab();
        if (!tab)
            return;
        if (focused_element_key(*tab, key))
            return;
        scroll_where_focused(*tab);
        // A bare f with nothing focused: labels on the links in view.
        if (key.key == Key::Letter && !key.ctrl && !key.alt && !key.shift
            && (key.letter == U'F' || key.letter == U'f')) {
            start_hints(*tab);
            return;
        }
        if (key.shift && extend_selection(*tab, key))
            return;
        if (key.key == Key::Escape && tab->selection) {
            clear_selection(*tab);
            return;
        }
        ChromeLayout const c = layout_chrome();
        int const page = std::max(theme.scroll_step, c.content.height - theme.scroll_step);
        switch (key.key) {
        case Key::Down: scroll_by(theme.scroll_step); break;
        case Key::Up: scroll_by(-theme.scroll_step); break;
        case Key::PageDown: scroll_by(page); break;
        case Key::Space: scroll_by(key.shift ? -page : page); break;
        case Key::PageUp: scroll_by(-page); break;
        case Key::Home: scroll_to_end(false); break;
        case Key::End: scroll_to_end(true); break;
        case Key::Backspace: go(key.shift ? +1 : -1); break;
        default: break;
        }
    }

    void edit_address(KeyEvent const& key)
    {
        switch (key.key) {
        case Key::Enter: {
            std::string const typed = address;
            blur_address();
            navigate(typed);
            break;
        }
        case Key::Escape:
            blur_address();
            sync_address();
            break;
        case Key::Backspace:
            if (select_all) {
                address.clear();
                caret = 0;
                select_all = false;
            } else if (caret > 0) {
                std::size_t const previous = previous_code_point(address, caret);
                address.erase(previous, caret - previous);
                caret = previous;
            }
            break;
        case Key::Delete:
            if (select_all) {
                address.clear();
                caret = 0;
                select_all = false;
            } else if (caret < address.size()) {
                address.erase(caret, next_code_point(address, caret) - caret);
            }
            break;
        case Key::Left:
            if (select_all) {
                select_all = false;
                caret = 0;
            } else {
                caret = previous_code_point(address, caret);
            }
            break;
        case Key::Right:
            if (select_all) {
                select_all = false;
                caret = address.size();
            } else {
                caret = next_code_point(address, caret);
            }
            break;
        case Key::Home:
            select_all = false;
            caret = 0;
            break;
        case Key::End:
            select_all = false;
            caret = address.size();
            break;
        default:
            return;
        }
        dirty.mark();
    }

    // --- An input method's composing text -------------------------------------

    // Shown at the focused field's caret, underlined, and part of nothing
    // until the method commits it as text; empty clears it.
    void commit_text(std::string const& text)
    {
        if (text.empty())
            return;
        if (pages_in_engines && !address_focus && !find_focus && !palette_open && menus.empty() && !hints_active) {
            ask_front([text](Browser& shell) { shell.commit_text(text); });
            return;
        }
        if (Tab* const tab = active_tab(); tab && !address_focus && !find_focus && !palette_open && menus.empty() && !hints_active) {
            if (std::optional<EditingFocus> const editing = editing_focus(*tab)) {
                // The composition ends with the method's text; with none
                // going on, the text goes in as one insertText, as typed.
                script_started = std::chrono::steady_clock::now();
                if (editing->realm->composing())
                    editing->realm->end_composition(text);
                else
                    editing->realm->edit("insertText", text);
                edited(*tab);
                return;
            }
        }
        for (char32_t const c : decode_utf8(text))
            text_input(c);
    }

    void set_preedit(std::string const& text)
    {
        if (find_focus) {
            preedit = text;
            preedit_owner = PreeditOwner::Find;
        } else if (address_focus) {
            preedit = text;
            preedit_owner = PreeditOwner::Address;
        } else if (pages_in_engines) {
            ask_front([text](Browser& shell) { shell.preedit(text); });
            return;
        } else if (Tab* const tab = tab_with_focused_control()) {
            // A rich editor composes in its DOM, as Chrome does: the page
            // hears each change (compositionupdate, insertCompositionText).
            if (std::optional<EditingFocus> const editing = editing_focus(*tab)) {
                if (text.empty() && !editing->realm->composing())
                    return;
                script_started = std::chrono::steady_clock::now();
                if (text.empty())
                    editing->realm->end_composition(std::string());
                else
                    editing->realm->compose(text);
                edited(*tab);
                return;
            }
            if (tab->controls.preedit == text && tab->controls.preedit_owner == tab->controls.focused)
                return;
            tab->controls.preedit = text;
            tab->controls.preedit_owner = tab->controls.focused;
            relayout(*tab);
        } else {
            return;
        }
        dirty.mark();
    }

    // Text or a key arrived, or focus moved: whatever was composing is over
    // (a method commits what it composed before anything else is typed).
    void clear_preedit()
    {
        if (!preedit.empty()) {
            preedit.clear();
            dirty.mark();
        }
        preedit_owner = PreeditOwner::None;
        for (Tab& tab : tabs) {
            // A rich editor's composition ends with what was composed (the
            // page's, or a frame's that has the focus).
            std::optional<EditingFocus> const editing = editing_focus(tab);
            bindings::Realm* const composing = editing && editing->realm->composing() ? editing->realm
                : tab.realm && tab.realm->composing()                                ? tab.realm.get()
                                                                                       : nullptr;
            if (composing) {
                script_started = std::chrono::steady_clock::now();
                composing->end_composition(std::nullopt);
                edited(tab);
            }
            if (!tab.controls.preedit.empty() || tab.controls.preedit_owner) {
                tab.controls.preedit.clear();
                tab.controls.preedit_owner = nullptr;
                relayout(tab);
                dirty.mark();
            }
        }
    }

    // The band along the window's edges that resizes it, when the shell
    // draws the frame: which edge or corner a point is in, or none.
    Browser::WindowRequest resize_edge_at(int x, int y) const
    {
        using Request = Browser::WindowRequest;
        // Eight CSS pixels, as the frames of the desktops' own windows give:
        // narrower and the band is missed, wider and the page's edge is lost.
        int const band = std::max(6, static_cast<int>(std::lround(8 * scale)));
        bool const left = x < band;
        bool const right = x >= width - band;
        bool const top = y < band;
        bool const bottom = y >= height - band;
        if (top && left)
            return Request::ResizeTopLeft;
        if (top && right)
            return Request::ResizeTopRight;
        if (bottom && left)
            return Request::ResizeBottomLeft;
        if (bottom && right)
            return Request::ResizeBottomRight;
        if (top)
            return Request::ResizeTop;
        if (bottom)
            return Request::ResizeBottom;
        if (left)
            return Request::ResizeLeft;
        if (right)
            return Request::ResizeRight;
        return Request::None;
    }

    // Composing text belongs to the field that had focus when it was set:
    // once focus has moved on, it is over.
    void drop_stale_preedit()
    {
        bool const stale = (preedit_owner == PreeditOwner::Address && !address_focus)
            || (preedit_owner == PreeditOwner::Find && !find_focus);
        if (stale) {
            preedit.clear();
            preedit_owner = PreeditOwner::None;
            dirty.mark();
        }
        for (Tab& tab : tabs) {
            if (tab.controls.preedit_owner && tab.controls.preedit_owner != tab.controls.focused) {
                tab.controls.preedit.clear();
                tab.controls.preedit_owner = nullptr;
                relayout(tab);
                dirty.mark();
            }
        }
    }

    // The caret's box of the focused field, window coordinates: where an
    // input method composes.
    std::optional<Rect> text_input_area()
    {
        drop_stale_preedit();
        ChromeLayout const c = layout_chrome();
        Theme const& t = theme;
        auto const caret_in = [&](Rect const& box, int text_left, std::string const& text, std::size_t at) {
            Rect const inner { box.x + t.border_width, box.y + t.border_width, box.width - 2 * t.border_width,
                box.height - 2 * t.border_width };
            // After the words before it, as the chrome's face measures them.
            std::u32string const before = decode_utf8(text.substr(0, std::min(at, text.size())));
            int const x = text_left + static_cast<int>(text_width(before, t.font_size) + 0.5f);
            return Rect { std::min(x, inner.right()), inner.y, 1, std::max(1, inner.height) };
        };
        if (palette_open)
            return caret_in(c.palette_box, c.palette_box.x + t.border_width + t.padding, palette_query, palette_caret);
        if (find_focus && find_open)
            return caret_in(c.find_box, c.find_box.x + t.border_width + t.padding, find_query, find_caret);
        if (address_focus)
            return caret_in(c.address, c.address.x + t.border_width + t.padding + 2, address, caret);
        if (pages_in_engines) {
            // The caret of a field of the page's, as its engine has it,
            // moved to where the page is in the window.
            Tab* const front = active_tab();
            if (!front || !front->engine)
                return std::nullopt;
            std::optional<Rect> area
                = front->engine->threaded ? front->page_text_input : front->engine->browser->text_input_area();
            if (area) {
                area->x += c.content.x;
                area->y += c.content.y;
            }
            return area;
        }
        Tab* const tab = tab_with_focused_control();
        if (!tab)
            return std::nullopt;
        // An editing host's caret, where the document's selection has it.
        if (std::optional<EditingFocus> const editing = editing_focus(*tab)) {
            std::optional<bindings::Realm::SelectionPoints> const points = editing->realm->selection();
            std::optional<EditingSurface> const surface = surface_of(*tab, editing->frame);
            std::optional<CaretBox> const box = points && surface ? caret_box(*surface, *points->focus, points->focus_offset) : std::nullopt;
            if (!box)
                return std::nullopt;
            return Rect { c.content.x + static_cast<int>(std::lround(surface->x + box->x)),
                c.content.y + static_cast<int>(std::lround(surface->y + box->top)) - tab->scroll_y, 1,
                std::max(1, static_cast<int>(std::lround(box->height))) };
        }
        // The control's box, in the page or in the frame it is in, moved by
        // where that frame's document sits on the page.
        std::vector<FrameStep> const chain
            = frames_to(*tab, frame_holding_in(tab->frames, tab->controls.focused->document()));
        layout::Fragment const& root = chain.empty() ? tab->layout.root : chain.back().view->layout.root;
        auto const [ox, oy] = origin_of(chain);
        layout::Fragment const* const box = fragment_for(root, tab->controls.focused);
        if (!box || !box->control || !box->control->focus_x)
            return std::nullopt;
        return Rect { c.content.x + static_cast<int>(std::lround(*box->control->focus_x + ox)),
            c.content.y + static_cast<int>(std::lround(box->control->y + oy)) - tab->scroll_y, 1,
            std::max(1, static_cast<int>(std::lround(box->control->height))) };
    }

    void text_input(char32_t code_point)
    {
        if (builtin_chooser && code_point >= 0x20 && code_point != 0x7F) {
            builtin_chooser->layout(layout_chrome().content, chooser_look());
            builtin_chooser->text(code_point);
            dirty.mark();
            return;
        }
        if (!address_focus && !find_focus && !palette_open && menus.empty() && front_key_sheet()) {
            key_sheet.text(code_point);
            dirty.mark();
            return;
        }
        if (!address_focus && !find_focus && !palette_open && menus.empty() && key_settings_up()) {
            key_settings.text(code_point);
            dirty.mark();
            return;
        }
        if (code_point < 0x20 || code_point == 0x7F || hints_active)
            return; // a hint's letters are keys, not text
        // Text while a rich editor composes: the method's commit, one code
        // point at a time (a window that has no whole commit to give).
        if (Tab* const tab = active_tab(); tab && !pages_in_engines && !address_focus && !find_focus && !palette_open) {
            if (std::optional<EditingFocus> const editing = editing_focus(*tab); editing && editing->realm->composing()) {
                std::string utf8;
                append_utf8(utf8, code_point);
                script_started = std::chrono::steady_clock::now();
                editing->realm->end_composition(utf8);
                edited(*tab);
                return;
            }
        }
        clear_preedit();
        if (!menus.empty()) {
            menu_letter(code_point);
            return;
        }
        if (Tab const* const front = active_tab(); pages_in_engines && front && front->page_modal) {
            ask_front([code_point](Browser& shell) { shell.text_input(code_point); });
            return;
        }
        if (palette_open) {
            type_into_palette(code_point);
            return;
        }
        if (find_focus) {
            type_into_find(code_point);
            return;
        }
        if (!address_focus && pages_in_engines) {
            ask_front([code_point](Browser& shell) { shell.text_input(code_point); });
            return;
        }
        if (!address_focus) {
            if (type_into_editing_host(code_point))
                return;
            type_into_control(code_point); // beforeinput and input with it
            return;
        }
        if (select_all) {
            address.clear();
            caret = 0;
            select_all = false;
        }
        std::string utf8;
        append_utf8(utf8, code_point);
        address.insert(caret, utf8);
        caret += utf8.size();
        dirty.mark();
    }

    // --- Painting ------------------------------------------------------------------

    // A button's icon is drawn four sevenths the button's size: sixteen px in
    // a button of twenty-eight, and in step with it at any scale.
    int icon_size() const { return std::max(8, theme.button_size * 4 / 7); }

    void paint_button(Rect const& rect, Icon icon, bool enabled, bool hovered, bool held = false)
    {
        if (hovered && enabled)
            frame.fill_round_rect(rect, theme.button_corner_radius,
                held ? theme.button_active_background : theme.button_hover_background);
        draw_icon(frame, icon, rect, icon_size(), enabled ? theme.toolbar_icon : theme.button_disabled_text);
    }

    // Only video pictures changed since the frame was painted: each is
    // painted again where that paint put it — the page's own layers over it
    // included, painted from the same layout at the same place — and the
    // rest of the window is left as it is. A frame of video costs the
    // player's rectangle, not the window.
    void paint_videos()
    {
        video_dirty = false;
        Tab const* const tab = active_tab();
        if (!tab || !tab->document)
            return;
        Stopwatch const painting(profile.video_paint_ms, &profile.last_paint_ms);
        ++profile.video_paints;
        ChromeLayout const c = layout_chrome();
        for (paint::PaintedPicture const& picture : tab->painted_pictures) {
            bool const video = std::any_of(tab->videos_seen.begin(), tab->videos_seen.end(), [&](auto const& seen) {
                auto const image = tab->images.find(seen.first);
                return image != tab->images.end() && image->second.bitmap.get() == picture.bitmap;
            });
            if (!video)
                continue;
            Bitmap part(picture.rect.width, picture.rect.height, theme.content_background);
            paint::paint_page(part, tab->layout, -static_cast<float>(picture.rect.x),
                -static_cast<float>(tab->scroll_y + picture.rect.y), &tab->backgrounds, &tab->scrolls, nullptr, &tab->shown_apart);
            frame.blit(part, c.content.x + picture.rect.x, c.content.y + picture.rect.y);
        }
        note_frame_painted(std::nullopt);
    }

    void paint()
    {
        Stopwatch const painting(profile.paint_ms, &profile.last_paint_ms);
        // When a theme's picture moved and nothing else changed, and nothing
        // floats over the header, the header is painted again and the page
        // under it is left as it was painted.
        bool const header_only = header_dirty && !dirty && !content_dirty && menus.empty() && !palette_open && !find_open;
        // The page's engine painted a video's new picture and nothing else
        // changed: the page's picture is put into the frame again, which the
        // engine has counted, and no paint of the window's is.
        // A security key's sheet over the page is painted with the window.
        bool const sheet_over_page = front_key_sheet() || key_settings_up();
        bool const video_only = pages_in_engines && content_dirty && !content_whole && !dirty && !header_dirty && !sheet_over_page;
        // The page's picture is new, the chrome is as it was painted, and
        // nothing of the shell's lies over the page: the picture goes into
        // the frame, and the header above it is left as it is.
        bool const page_alone = pages_in_engines && content_dirty && !dirty && !header_dirty && menus.empty() && !palette_open && !sheet_over_page;
        // The page's pictures are layers under the shell's frame: a new one,
        // or the same ones moved by a scroll, is another plan and nothing
        // painted here, whatever of the shell's lies over the page.
        if (page_in_layers() && content_dirty && !dirty && !header_dirty) {
            content_dirty = false;
            content_whole = false;
            return;
        }
        // A picture that moves starts its clock when it is first shown.
        for (ThemeLayers* const surface : { &frame_pictures, &toolbar_pictures, &tab_background_pictures }) {
            for (ThemeLayers::Layer& layer : surface->layers) {
                if (layer.animation && layer.next_frame_at < 0)
                    layer.next_frame_at = script_now() + layer.animation->delay_ms();
            }
        }
        if (header_only) {
            ++profile.header_paints;
        } else if (video_only) {
            // counted where it was painted
        } else {
            ++profile.paints;
            profile.painted_pixels += static_cast<std::uint64_t>(frame.width()) * static_cast<std::uint64_t>(frame.height());
            // The page is painted whole, its videos' pictures as they are now.
            video_dirty = false;
            if (Tab* const shown = active_tab())
                shown->painted_pictures.clear();
        }
        drop_stale_preedit();
        ChromeLayout const c = layout_chrome();
        Tab const* const tab = active_tab();
        net::Url const* const url = tab && tab->current() ? &tab->current()->final_url : nullptr;
        // An engine's frame is its page's: no header is drawn in it.
        if (!engine_self && !page_alone)
            paint_header(c, tab, url);
        if (header_only) {
            header_dirty = false;
            // What a header painted alone can reach: down to the page.
            note_frame_painted(Rect { 0, 0, width, std::max(c.content.y, c.bookmarks_bar.is_empty() ? c.toolbar.bottom() : c.bookmarks_bar.bottom()) });
            return;
        }
        paint_below(c, tab);
        note_frame_painted(std::nullopt);
    }

    // The tab strip, the toolbar with the bookmarks bar, and the find bar.
    void paint_header(ChromeLayout const& c, Tab const* const tab, net::Url const* const url)
    {
        Theme const& t = theme;

        // The header — the tab strip and the toolbar — begins as the frame:
        // its color, another when the window is not the one in front, and
        // over it the theme's pictures. Everything after composites, so
        // whatever a theme makes translucent lets the frame through.
        // It runs down through the bookmarks bar while that is shown: the bar
        // is the toolbar's second row, and a theme flows into it.
        Rect const header { 0, 0, width, c.bookmarks_bar.is_empty() ? c.toolbar.bottom() : c.bookmarks_bar.bottom() };
        frame.fill_rect(header, window_active ? t.chrome_background : t.chrome_background_inactive);
        paint_pictures(frame_pictures, header, { header });

        // Tab strip.
        for (std::size_t i = 0; i < c.tabs.size(); ++i) {
            Rect const rect = c.tabs[i];
            bool const is_active = i == active;
            bool const hovered = (hover == Hover::Tab || hover == Hover::TabClose) && hover_index == i;
            // Attached, only the top corners round: the shape runs on below
            // the tab by the corners' height and is cut off at the tab's
            // foot, not left for the toolbar to cover — a toolbar with an
            // alpha would show it. Floating, the tab is its own rounded box.
            bool const floating = t.tab_shape == TabShape::Floating;
            Rect const shape { rect.x, rect.y, rect.width, rect.height + (floating ? 0 : t.tab_corner_radius) };
            auto const fill_tab = [&](Color color) {
                // A tab the color of the frame is a tab that shows the frame.
                if (color == t.chrome_background)
                    return;
                frame.set_clip(rect);
                frame.fill_round_rect(shape, t.tab_corner_radius, color);
                frame.set_clip(std::nullopt);
            };
            auto const tab_pictures = [&](ThemeLayers& pictures) {
                if (pictures.layers.empty())
                    return;
                std::vector<Rect> rows = Bitmap::round_rect_bands(shape, t.tab_corner_radius);
                for (Rect& row : rows) // cut off at the tab's foot, as its fill is
                    row.height = std::max(0, std::min(row.bottom(), rect.bottom()) - row.y);
                paint_pictures(pictures, header, rows);
            };
            if (is_active) {
                // The tab in front is of a piece with the toolbar: its color,
                // and the toolbar's pictures carried up into it.
                fill_tab(t.tab_active_background);
                tab_pictures(toolbar_pictures);
            } else {
                // Any other wears its color at rest and its pictures, and the
                // pointer's color goes over both.
                fill_tab(t.tab_inactive_background);
                tab_pictures(tab_background_pictures);
                if (hovered)
                    fill_tab(t.tab_hover_background);
            }
            // The tab in front wears the theme's line, when the theme names
            // one: along its top where tabs are attached, around it where
            // they float — the outline that browser gives its tab in front.
            if (is_active && t.tab_line.a != 0) {
                if (floating)
                    frame.fill_round_box(rect, t.tab_corner_radius, t.border_width, t.tab_line, Color::rgba(0, 0, 0, 0));
                else
                    frame.fill_rect(Rect { rect.x + t.tab_corner_radius, rect.y, std::max(0, rect.width - 2 * t.tab_corner_radius),
                                        std::max(2, t.border_width * 2) },
                        t.tab_line);
            }
            // A tab in a container wears the container's colour along its top.
            if (Browser::Container const* const container = container_named(tabs[i].container)) {
                int const stripe = std::max(2, t.border_width * 2);
                frame.fill_rect(Rect { rect.x + t.tab_corner_radius, rect.y, std::max(0, rect.width - 2 * t.tab_corner_radius), stripe },
                    container->color);
            }
            if (tabs[i].pinned) {
                // A pinned tab is its icon, in the middle of it: the page's
                // own, or a sheet of paper for a page that has none. No
                // title, and nothing to close it by.
                int const size = t.tab_icon_size;
                if (tabs[i].favicon) {
                    frame.draw_scaled(*tabs[i].favicon,
                        Rect { rect.x + (rect.width - size) / 2, rect.y + (rect.height - size) / 2, size, size });
                } else {
                    draw_icon(frame, Icon::Page, rect, size, is_active ? t.tab_text : t.chrome_text_muted);
                }
                continue;
            }
            Rect const close = c.tab_close_buttons[i];
            float text_x = static_cast<float>(rect.x + t.padding + 2);
            if (!is_active && security_keys->has_request(key_owner(tabs[i]))) {
                // A tab behind with a security key's request wears a key in
                // the accent before its title: its sheet shows when it is
                // the tab in front.
                int const size = t.tab_icon_size;
                draw_icon(frame, Icon::Key, Rect { rect.x + t.padding + 2, rect.y + (rect.height - size) / 2, size, size }, size, t.accent);
                text_x += static_cast<float>(size + t.padding);
            } else if (tabs[i].favicon) {
                // The icon before the title, which moves over only when one
                // decoded, so a page without one paints as it always did.
                int const size = t.tab_icon_size;
                Rect const icon { rect.x + t.padding + 2, rect.y + (rect.height - size) / 2, size, size };
                frame.draw_scaled(*tabs[i].favicon, icon);
                text_x += static_cast<float>(size + t.padding);
            }
            float const max_width = static_cast<float>(close.x - t.padding) - text_x;
            std::u32string const title
                = ellipsize(decode_utf8(tab_title(tabs[i])), max_width, t.tab_font_size);
            draw_text(frame, title, text_x, centered_baseline(rect, t.tab_font_size), t.tab_font_size,
                is_active ? t.tab_text : t.chrome_text_muted);
            bool const close_hover = hover == Hover::TabClose && hover_index == i;
            if (close_hover)
                frame.fill_round_rect(close, close.width / 2, t.button_hover_background);
            // The cross is two thirds the size of the round it sits in.
            draw_icon(frame, Icon::Close, close, std::max(8, close.width * 2 / 3),
                is_active ? t.tab_text : close_hover ? t.chrome_text : t.chrome_text_muted);
        }
        if (hover == Hover::NewTab)
            frame.fill_round_rect(c.new_tab_button, t.button_corner_radius, t.button_hover_background);
        draw_icon(frame, Icon::Plus, c.new_tab_button, icon_size(), t.chrome_text);
        if (c.window_controls) {
            // The window's own controls: a line, a square, a cross.
            auto const button = [&](Rect const& rect, Hover which, Icon icon) {
                if (hover == which)
                    frame.fill_round_rect(rect, t.button_corner_radius, t.button_hover_background);
                draw_icon(frame, icon, rect, icon_size(), t.chrome_text);
            };
            button(c.minimize_button, Hover::Minimize, Icon::Minimize);
            button(c.maximize_button, Hover::Maximize, Icon::Maximize);
            button(c.close_button, Hover::WindowClose, Icon::Close);
        }

        // Toolbar — and under it the bookmarks bar, which is of a piece with
        // it: its color, its pictures, and the line along its foot moved down
        // to the bar's.
        Rect const toolbar_rows { c.toolbar.x, c.toolbar.y, c.toolbar.width, header.bottom() - c.toolbar.y };
        frame.fill_rect(toolbar_rows, t.toolbar_background);
        paint_pictures(toolbar_pictures, header, { toolbar_rows });
        frame.fill_rect(Rect { 0, toolbar_rows.bottom() - t.border_width, width, t.border_width },
            t.chrome_border);
        // The line a theme may draw along the toolbar's top, broken where
        // the tab in front runs into the toolbar — which a floating tab
        // does not.
        if (t.toolbar_top_separator.a != 0) {
            Rect const front = active < c.tabs.size() && t.tab_shape == TabShape::Attached ? c.tabs[active] : Rect {};
            int const gap_from = front.is_empty() ? width : std::clamp(front.x, 0, width);
            int const gap_to = front.is_empty() ? width : std::clamp(front.right(), gap_from, width);
            frame.fill_rect(Rect { 0, c.toolbar.y, gap_from, t.border_width }, t.toolbar_top_separator);
            frame.fill_rect(Rect { gap_to, c.toolbar.y, width - gap_to, t.border_width }, t.toolbar_top_separator);
        }
        paint_button(c.back_button, Icon::Back, can_go(-1), hover == Hover::Back, pressed == Hover::Back);
        paint_button(c.forward_button, Icon::Forward, can_go(+1), hover == Hover::Forward, pressed == Hover::Forward);
        paint_button(c.reload_button, Icon::Reload, tab && tab->current() != nullptr,
            hover == Hover::Reload, pressed == Hover::Reload);
        paint_button(c.reader_button, Icon::Reader, reader_available(), hover == Hover::Reader, pressed == Hover::Reader);
        paint_button(c.star_button, page_bookmarked() ? Icon::StarFilled : Icon::Star, can_bookmark_page(), hover == Hover::Star,
            pressed == Hover::Star);

        // The bookmarks bar: each bookmark its icon — the page's own, a
        // folder's, or a blank sheet — and its title in the toolbar's text
        // color, the one under the pointer lit as a toolbar button is; the
        // chevrons at the right end when some did not fit.
        for (std::size_t i = 0; i < c.bookmark_items.size(); ++i) {
            BookmarkNode const* const node = bookmarks.find(c.bookmark_ids[i]);
            if (!node)
                continue;
            Rect const& item = c.bookmark_items[i];
            if (hover == Hover::Bookmark && hover_index == i)
                frame.fill_round_rect(item, t.button_corner_radius,
                    pressed == Hover::Bookmark ? t.button_active_background : t.button_hover_background);
            Rect const icon { item.x + t.padding, item.y + (item.height - t.tab_icon_size) / 2, t.tab_icon_size, t.tab_icon_size };
            if (std::shared_ptr<Bitmap const> const picture = node->folder ? nullptr : bookmark_icon(*node))
                frame.draw_scaled(*picture, icon);
            else
                draw_icon(frame, node->folder ? Icon::Folder : Icon::Page, icon, t.tab_icon_size, t.toolbar_text);
            float const text_x = static_cast<float>(icon.right() + t.padding);
            float const room = static_cast<float>(item.right() - t.padding) - text_x;
            if (room > 0) {
                draw_text(frame, ellipsize(decode_utf8(bookmark_label(*node)), room, t.font_size), text_x,
                    centered_baseline(item, t.font_size), t.font_size, t.toolbar_text);
            }
        }
        if (!c.bookmarks_overflow.is_empty()) {
            if (hover == Hover::BookmarksOverflow)
                frame.fill_round_rect(c.bookmarks_overflow, t.button_corner_radius, t.button_hover_background);
            draw_icon(frame, Icon::Chevrons, c.bookmarks_overflow, icon_size(), t.toolbar_text);
        }
        paint_button(c.menu_button, Icon::Menu, true, hover == Hover::MenuButton || main_menu_open);
        // The toolbar button the keyboard is on wears a ring in the accent.
        if (chrome_focus && *chrome_focus != ChromeStop::Address) {
            Rect const button = chrome_stop_rect(c, *chrome_focus);
            int const ring = std::max(2, static_cast<int>(std::lround(2 * scale)));
            frame.fill_round_box(Rect { button.x - 1, button.y - 1, button.width + 2, button.height + 2 },
                t.button_corner_radius + 1, ring, t.accent, Color::rgba(0, 0, 0, 0));
        }

        // Address bar.
        // A field with the focus wears its own colors, which a theme may
        // set apart from the field at rest.
        Color const address_fill = address_focus ? t.address_background_focus : t.address_background;
        Color const address_ink = address_focus ? t.address_text_focus : t.address_text;
        frame.fill_round_box(c.address, t.address_corner_radius, t.border_width,
            address_focus ? t.address_border_focus : t.address_border, address_fill);
        Rect const inner { c.address.x + t.border_width, c.address.y + t.border_width,
            c.address.width - 2 * t.border_width, c.address.height - 2 * t.border_width };
        int text_left = inner.x + t.padding + 2;
        if (url && is_web_scheme(url->scheme) && !address_focus) {
            // A site reached only through a certificate exception the reader
            // made is not secure, and says so in words, as Chrome does.
            bool const excepted = url->scheme == "https" && platform::host_has_certificate_exception(host_of(*url));
            int const dot = std::max(4, t.address_height / 4);
            frame.fill_round_rect(Rect { text_left, inner.y + (inner.height - dot) / 2, dot, dot },
                dot / 2, url->scheme == "https" && !excepted ? t.secure_indicator : t.insecure_indicator);
            text_left += dot + t.padding;
            if (excepted) {
                std::u32string const words = U"Not secure";
                Rect const local { 0, 0, inner.width, inner.height };
                draw_text(frame, words, static_cast<float>(text_left), static_cast<float>(inner.y) + centered_baseline(local, t.font_size),
                    t.font_size, t.insecure_indicator);
                text_left += static_cast<int>(text_width(words, t.font_size) + 0.5f) + 2 * t.padding;
            }
        }
        Rect const text_area { text_left, inner.y, std::max(0, inner.right() - t.padding - text_left),
            inner.height };
        if (!text_area.is_empty()) {
            // Drawn onto the field through a clip, and not onto a strip of
            // the field's color laid over it: a field a theme makes
            // translucent must stay so under its text.
            frame.set_clip(text_area);
            // The composing text of an input method sits at the caret,
            // underlined, and the caret stands after it.
            std::u32string const composing
                = address_focus && preedit_owner == PreeditOwner::Address ? decode_utf8(preedit) : std::u32string();
            std::size_t const caret_index = decode_utf8(address.substr(0, caret)).size();
            std::u32string text = decode_utf8(address);
            text.insert(std::min(caret_index, text.size()), composing);
            Rect const local { 0, 0, text_area.width, text_area.height };
            float const baseline = static_cast<float>(text_area.y) + centered_baseline(local, t.font_size);
            // Where the words before a place end, as the chrome's face measures them.
            auto const reach = [&](std::size_t count) {
                return static_cast<int>(text_width_to(text, count, t.font_size) + 0.5f);
            };
            bool const selected = address_focus && select_all && !text.empty();
            if (selected)
                frame.fill_rect(Rect { text_area.x, text_area.y + 2, static_cast<int>(text_width(text, t.font_size) + 0.5f),
                                    text_area.height - 4 },
                    t.address_selection);
            draw_text(frame, text, static_cast<float>(text_area.x), baseline, t.font_size,
                selected ? t.address_selection_text : address_ink);
            if (!composing.empty()) {
                int const from = reach(caret_index);
                int const to = reach(caret_index + composing.size());
                frame.fill_rect(Rect { text_area.x + from, text_area.y + text_area.height - 6, to - from, 1 }, address_ink);
            }
            if (address_focus && caret_shown()) {
                int const caret_x = reach(caret_index + composing.size());
                frame.fill_rect(Rect { text_area.x + caret_x, text_area.y + 4, 1, text_area.height - 8 }, t.accent);
            }
            frame.set_clip(std::nullopt);
        }

        // A page's question: the site and what it asks, and the answers.
        if (!c.permission_bar.is_empty() && tab) {
            frame.fill_rect(c.permission_bar, t.chrome_background);
            frame.fill_rect(Rect { 0, c.permission_bar.bottom() - t.border_width, width, t.border_width }, t.chrome_border);
            auto const text_button = [&](Rect const& box, std::string_view label, bool primary, bool hovered) {
                // The answer that grants is the one in the accent; its words
                // are in whichever of the chrome's two colors reads on it.
                Color const fill = primary ? t.accent : hovered ? t.button_hover_background : t.address_background;
                frame.fill_round_box(box, t.address_corner_radius, t.border_width,
                    primary ? t.accent : hovered ? t.address_border_focus : t.address_border, fill);
                if (primary && hovered)
                    frame.fill_round_rect(box, t.address_corner_radius, Color::rgba(0xff, 0xff, 0xff, 0x26));
                std::u32string const words = decode_utf8(std::string(label));
                float const words_width = text_width(words, t.font_size);
                int const accent_light = (2126 * t.accent.r + 7152 * t.accent.g + 722 * t.accent.b) / 10000; // 0 to 255
                Color const ink = !primary ? t.chrome_text : accent_light > 140 ? Color::rgb(0x10, 0x12, 0x16) : Color::rgb(0xff, 0xff, 0xff);
                draw_text(frame, words, static_cast<float>(box.x) + (static_cast<float>(box.width) - words_width) / 2,
                    centered_baseline(box, t.font_size), t.font_size, ink);
            };
            text_button(c.permission_allow, "Allow", true, hover == Hover::PermissionAllow || question_focus == 0);
            text_button(c.permission_block, "Block", false, hover == Hover::PermissionBlock || question_focus == 1);
            paint_button(c.permission_close, Icon::Close, true, hover == Hover::PermissionClose || question_focus == 2, pressed == Hover::PermissionClose);
            // The keyboard's answer has the focus ring: the accent, two
            // pixels out from the button with a pixel's gap, as a focused
            // field's.
            if (question_focus) {
                Rect const& focused = *question_focus == 0 ? c.permission_allow : *question_focus == 1 ? c.permission_block : c.permission_close;
                Rect const ring { focused.x - 3, focused.y - 3, focused.width + 6, focused.height + 6 };
                frame.fill_round_box(ring, t.address_corner_radius + 3, 2, t.accent, Color::rgba(0, 0, 0, 0));
            }
            Rect const label { t.padding * 2, c.permission_bar.y, std::max(0, c.permission_allow.x - 4 * t.padding), t.find_height };
            if (std::string const* const site = notification_question(*tab); site != nullptr && label.width > 0) {
                // The site in the chrome's own color, the question after it
                // muted. In a narrow window the question is said shorter
                // before the site's name is cut, and the name keeps what the
                // question leaves: what is asked matters as much as who asks.
                std::u32string const whole_name = decode_utf8(site_shown(*site));
                float const room = static_cast<float>(label.width);
                std::u32string question = decode_utf8(" wants to show notifications");
                if (text_width(whole_name, t.font_size) + text_width(question, t.font_size) > room)
                    question = decode_utf8(": notifications?");
                float const question_width = text_width(question, t.font_size);
                std::u32string const name = ellipsize(whole_name, std::max(room - question_width, room * 0.4f), t.font_size);
                float const baseline = centered_baseline(label, t.font_size);
                draw_text(frame, name, static_cast<float>(label.x), baseline, t.font_size, t.chrome_text);
                float const name_width = text_width(name, t.font_size);
                if (room - name_width > 0)
                    draw_text(frame, ellipsize(question, room - name_width, t.font_size),
                        static_cast<float>(label.x) + name_width, baseline, t.font_size, t.chrome_text_muted);
            }
        }

        // Find bar: the query box and the count of matches.
        if (find_open) {
            frame.fill_rect(c.find_bar, t.chrome_background);
            frame.fill_rect(Rect { 0, c.find_bar.bottom() - t.border_width, width, t.border_width },
                t.chrome_border);
            Color const find_fill = find_focus ? t.address_background_focus : t.address_background;
            Color const find_ink = find_focus ? t.address_text_focus : t.address_text;
            frame.fill_round_box(c.find_box, t.address_corner_radius, t.border_width,
                find_focus ? t.address_border_focus : t.address_border, find_fill);
            Rect const box_inner { c.find_box.x + t.border_width, c.find_box.y + t.border_width,
                c.find_box.width - 2 * t.border_width, c.find_box.height - 2 * t.border_width };
            Rect const box_text { box_inner.x + t.padding, box_inner.y,
                std::max(0, box_inner.width - 2 * t.padding), box_inner.height };
            if (!box_text.is_empty()) {
                frame.set_clip(box_text); // onto the box itself, as the address bar's text is
                std::u32string const composing
                    = find_focus && preedit_owner == PreeditOwner::Find ? decode_utf8(preedit) : std::u32string();
                std::size_t const caret_index = decode_utf8(find_query.substr(0, find_caret)).size();
                std::u32string query = decode_utf8(find_query);
                query.insert(std::min(caret_index, query.size()), composing);
                Rect const local { 0, 0, box_text.width, box_text.height };
                float const baseline = static_cast<float>(box_text.y) + centered_baseline(local, t.font_size);
                auto const reach = [&](std::size_t count) {
                    return static_cast<int>(text_width_to(query, count, t.font_size) + 0.5f);
                };
                if (find_focus && find_select_all && !query.empty())
                    frame.fill_rect(Rect { box_text.x, box_text.y + 2, static_cast<int>(text_width(query, t.font_size) + 0.5f),
                                        box_text.height - 4 },
                        t.address_selection);
                draw_text(frame, ellipsize(query, static_cast<float>(box_text.width), t.font_size),
                    static_cast<float>(box_text.x), baseline, t.font_size,
                    find_focus && find_select_all && !query.empty() ? t.address_selection_text : find_ink);
                if (!composing.empty()) {
                    int const from = reach(caret_index);
                    int const to = reach(caret_index + composing.size());
                    frame.fill_rect(Rect { box_text.x + from, box_text.y + box_text.height - 6, to - from, 1 }, find_ink);
                }
                if (find_focus && caret_shown()) {
                    int const caret_x = reach(caret_index + composing.size());
                    frame.fill_rect(Rect { box_text.x + caret_x, box_text.y + 4, 1, box_text.height - 8 }, t.accent);
                }
                frame.set_clip(std::nullopt);
            }
            std::string const count = tab ? find_status(*tab) : std::string();
            if (!count.empty()) {
                Rect const label { c.find_box.right() + 2 * t.padding, c.find_bar.y,
                    std::max(0, width - c.find_box.right() - 3 * t.padding), t.find_height };
                draw_text(frame, decode_utf8(count), static_cast<float>(label.x),
                    centered_baseline(label, t.font_size), t.font_size, t.chrome_text_muted);
            }
        }

    }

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
    // stylesheets' pictures changing.
    std::uint64_t tall_epoch(Tab const& tab) const
    {
        std::uint64_t folded = dirty.generation * 0x9E3779B97F4A7C15ull ^ tab.paint_epoch * 0xBF58476D1CE4E5B9ull;
        folded ^= tab.backgrounds.size() * 0x94D049BB133111EBull;
        folded ^= planes_fold; // a box that comes to be shown apart, or no longer is, is in the bands or out of them
        for (auto const& [url, picture] : tab.backgrounds)
            folded ^= static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(picture.get())) * 0x100000001B3ull;
        return folded;
    }

    // The sticky boxes painted apart, for the layout the tab has now.
    void refresh_sticky_apart(Tab const& tab)
    {
        if (sticky_apart_layouts == profile.relayouts && sticky_apart_root == &tab.layout.root)
            return;
        sticky_apart.clear();
        for (layout::Fragment const* box : paint::sticky_apart_boxes(tab.layout))
            sticky_apart.insert(box);
        sticky_apart_layouts = profile.relayouts;
        sticky_apart_root = &tab.layout.root;
    }

    // --- Boxes shown apart as planes ------------------------------------
    //
    // A box whose transform or opacity an animation runs is not painted
    // into the page's bands. It is painted once, alone, as a plane, and
    // handed to the window with where it will be over the next seconds:
    // the window's compositor moves it frame by frame, however long the
    // page's thread is kept, and the page paints nothing while it moves.
    // (SASHFOLD_PLANES=0: every box is painted into the bands, as before.)
    static bool planes_wanted()
    {
        static bool const wanted = [] {
            char const* const value = std::getenv("SASHFOLD_PLANES");
            return !(value && value[0] == '0');
        }();
        return wanted;
    }
    static std::uint64_t fold(std::uint64_t seed, std::uint64_t value)
    {
        std::uint64_t z = seed + 0x9E3779B97F4A7C15ull + value;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    static std::uint64_t fold(std::uint64_t seed, double value)
    {
        std::uint64_t raw = 0;
        std::memcpy(&raw, &value, sizeof raw);
        return fold(seed, raw);
    }
    static std::uint64_t fold(std::uint64_t seed, void const* value)
    {
        return fold(seed, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(value)));
    }
    static std::uint64_t fold(std::uint64_t seed, Rect const& value)
    {
        return fold(fold(seed, static_cast<std::uint64_t>(static_cast<std::uint32_t>(value.x)) << 32 | static_cast<std::uint32_t>(value.y)),
            static_cast<std::uint64_t>(static_cast<std::uint32_t>(value.width)) << 32 | static_cast<std::uint32_t>(value.height));
    }

    // Where the box will be: its animations read at the frames to come
    // (css::animated_styles_at), each as where a point measured from the
    // box's corner lands on the page. One round of a single animation that
    // never ends, when it is short; else the next four seconds, said again
    // before they run out. False when the box cannot be followed (it would
    // pass behind the viewer).
    bool sample_plane(Tab const& tab, css::DocumentAnimations const& animations, dom::Element const& element, layout::Fragment const& box,
        std::vector<css::Animation const*> const& list, double corner_x, double corner_y, Rect const& ink, KeptPlane& kept) const
    {
        double const doc_now = *animations.now;
        double const frame_ms = 1000.0 / 60.0;
        double step = frame_ms;
        std::size_t count = 241;
        bool repeats = false;
        if (list.size() == 1) {
            css::Animation const& one = *list.front();
            css::EffectTiming const& timing = one.effect->timing;
            css::ComputedTiming const computed = one.effect->computed_timing();
            double const rate = std::abs(one.playback_rate);
            if (std::isinf(timing.iterations) && computed.duration > 0 && rate > 0 && computed.phase == css::AnimationPhase::Active
                && !one.pending()) {
                bool const there_and_back = timing.direction == css::PlaybackDirection::Alternate
                    || timing.direction == css::PlaybackDirection::AlternateReverse;
                double const period = computed.duration * (there_and_back ? 2 : 1) / rate;
                if (period <= 4000) {
                    count = std::max<std::size_t>(2, static_cast<std::size_t>(std::ceil(period / frame_ms)));
                    step = period / static_cast<double>(count);
                    repeats = true;
                }
            }
        }
        std::vector<double> times(count);
        for (std::size_t i = 0; i < count; ++i)
            times[i] = doc_now + static_cast<double>(i) * step;
        std::vector<css::ComputedStyle> const styles = css::animated_styles_at(element, *tab.style_set, tab.styles, times);
        if (styles.size() != count)
            return false;
        auto motion = std::make_shared<PlaneMotion>();
        motion->first_ms = *animations.clock_origin + doc_now;
        motion->step_ms = step;
        motion->repeats = repeats;
        motion->to_page.reserve(count);
        motion->opacity.reserve(count);
        double left = 1e18, top = 1e18, right = -1e18, bottom = -1e18;
        for (css::ComputedStyle const& style : styles) {
            css::Matrix4 const matrix = style.transforms ? style.transforms->matrix(static_cast<double>(box.width), static_cast<double>(box.height))
                                                         : css::Matrix4 {};
            css::PlaneTransform const placed = css::PlaneTransform::translation(corner_x, corner_y) * css::PlaneTransform::of(matrix);
            double l = 0, t = 0, r = 0, b = 0;
            if (!placed.map_rect(ink.x, ink.y, ink.width, ink.height, l, t, r, b))
                return false;
            left = std::min(left, l);
            top = std::min(top, t);
            right = std::max(right, r);
            bottom = std::max(bottom, b);
            motion->to_page.push_back(placed.h);
            motion->opacity.push_back(std::clamp(style.opacity, 0.0f, 1.0f));
        }
        if (!(right > left) || !(bottom > top) || right - left > 1e6 || bottom - top > 1e6)
            return false;
        int const x0 = static_cast<int>(std::floor(left)) - 2;
        int const y0 = static_cast<int>(std::floor(top)) - 2;
        kept.reach = Rect { x0, y0, static_cast<int>(std::ceil(right)) + 2 - x0, static_cast<int>(std::ceil(bottom)) + 2 - y0 };
        kept.motion = std::move(motion);
        kept.sampled_to_ms = doc_now + static_cast<double>(count - 1) * step;
        return true;
    }

    struct ActivePlane {
        KeptPlane* kept = nullptr;
        layout::Fragment const* box = nullptr;
    };

    // The boxes shown apart at this painting, in the order they paint: those
    // an animation moves in nothing but transform and opacity, that can be
    // painted as planes, and that nothing painted after them paints over
    // (the painter is asked, by painting where each goes with and without
    // what comes after it: paint::ApartBoxes).
    std::vector<ActivePlane> refresh_planes(Tab const& tab)
    {
        struct Candidate {
            dom::Element const* element = nullptr;
            layout::Fragment const* box = nullptr;
            std::vector<css::Animation const*> list;
            KeptPlane kept;
        };
        std::vector<Candidate> candidates;
        css::DocumentAnimations* const animations = tab.document ? css::DocumentAnimations::find(*tab.document) : nullptr;
        if (planes_wanted() && animations != nullptr && animations->now && animations->clock_origin && tab.style_set
            && tab.layout.root.style != nullptr && !tab.layout.vertical) {
            static constexpr std::string_view moves[] = { "transform", "translate", "rotate", "scale", "opacity" };
            std::unordered_map<dom::Element const*, std::vector<css::Animation const*>> by_element;
            std::unordered_set<dom::Element const*> refused;
            for (std::shared_ptr<css::Animation> const& animation : animations->animations()) {
                css::KeyframeEffect const* const effect = animation->effect.get();
                if (effect == nullptr || effect->target == nullptr || effect->pseudo != css::PseudoElement::None)
                    continue;
                if (!effect->is_current() && !effect->in_effect())
                    continue;
                bool only_moves = !effect->target_properties().empty();
                for (std::string const& name : effect->target_properties())
                    only_moves = only_moves && std::find(std::begin(moves), std::end(moves), name) != std::end(moves);
                if (!only_moves)
                    refused.insert(effect->target);
                else
                    by_element[effect->target].push_back(animation.get());
            }
            for (auto& [element, list] : by_element) {
                if (refused.contains(element))
                    continue;
                bool const running = std::any_of(list.begin(), list.end(), [](css::Animation const* one) {
                    return one->play_state() == css::PlayState::Running && one->effect->is_current();
                });
                if (!running)
                    continue;
                layout::Fragment const* const box = fragment_for(tab.layout.root, element);
                if (box == nullptr || box->style == nullptr || box->element != element || !paint::can_paint_plane(*box))
                    continue;
                // A box layout turns for a vertical page, one that hides its
                // back, one measured in its content box and one seen in its
                // parent's perspective are painted by their page, as before.
                css::ComputedStyle const& style = *box->style;
                if (style.transforms
                    && (style.transforms->frame != 0 || style.transforms->backface_hidden || style.transforms->box == css::TransformBox::ContentBox
                        || style.transforms->box == css::TransformBox::FillBox))
                    continue;
                dom::Node const* const above = dom::flat_parent(*element);
                auto const parent = above != nullptr && above->is_element() ? tab.styles.find(static_cast<dom::Element const*>(above)) : tab.styles.end();
                if (parent == tab.styles.end() || parent->second.perspective)
                    continue;
                candidates.push_back({ element, box, std::move(list), {} });
            }
            std::sort(candidates.begin(), candidates.end(), [](Candidate const& a, Candidate const& b) { return std::less<>()(a.element, b.element); });
        }

        // Where each will be, worked out again when its animations or its
        // box changed, or what was worked out is about to run out.
        for (auto candidate = candidates.begin(); candidate != candidates.end();) {
            layout::Fragment const& box = *candidate->box;
            KeptPlane& kept = candidate->kept;
            if (auto const was = std::find_if(kept_planes.begin(), kept_planes.end(), [&](KeptPlane const& one) { return one.element == candidate->element; });
                was != kept_planes.end())
                kept = *was;
            kept.element = candidate->element;
            // The box's corner before any move along the page, which layout
            // makes by moving the box itself.
            css::Matrix4 const matrix = box.style->transforms ? box.style->transforms->matrix(static_cast<double>(box.width), static_cast<double>(box.height))
                                                             : css::Matrix4 {};
            bool const moved = matrix.is_translation_2d();
            double const corner_x = static_cast<double>(box.x) - (moved ? matrix.m[3][0] : 0);
            double const corner_y = static_cast<double>(box.y) - (moved ? matrix.m[3][1] : 0);
            std::optional<Rect> const bounds = paint::plane_bounds(box);
            if (!bounds) {
                candidate = candidates.erase(candidate);
                continue;
            }
            Rect const ink { bounds->x - static_cast<int>(std::floor(box.x)), bounds->y - static_cast<int>(std::floor(box.y)), bounds->width + 1, bounds->height + 1 };
            std::uint64_t key = fold(fold(0x51AB5u, std::round(corner_x * 16)), std::round(corner_y * 16));
            key = fold(fold(fold(key, static_cast<double>(box.width)), static_cast<double>(box.height)), ink);
            for (css::Animation const* one : candidate->list) {
                key = fold(fold(key, one), one->effect.get());
                key = fold(fold(key, one->start_time.value_or(-1e300)), one->hold_time.value_or(-1e300));
                key = fold(fold(key, one->playback_rate), static_cast<std::uint64_t>(one->pending() ? 1 : 0) | static_cast<std::uint64_t>(one->play_state()) << 8);
                css::EffectTiming const& timing = one->effect->timing;
                key = fold(fold(fold(key, timing.delay), timing.end_delay), timing.iterations);
                key = fold(fold(fold(key, timing.duration.value_or(-1)), timing.iteration_start), static_cast<std::uint64_t>(timing.direction));
                key = fold(fold(key, static_cast<std::uint64_t>(one->effect->keyframes().size())), one->effect->keyframes().data());
            }
            bool const stands = kept.motion && kept.motion_key == key && (kept.motion->repeats || *animations->now + 1500 < kept.sampled_to_ms);
            if (!stands) {
                if (!sample_plane(tab, *animations, *candidate->element, box, candidate->list, corner_x, corner_y, ink, kept)) {
                    candidate = candidates.erase(candidate);
                    continue;
                }
                kept.motion_key = key;
            }
            ++candidate;
        }

        // Which of them nothing paints over. The answer for one stands while
        // the rest of the page does: its styles and tree, what its boxes
        // scroll, and which other boxes are apart.
        std::uint64_t page_state = fold(fold(0x9A6Eu, tab.paint_epoch), tab.paint_clock - tab.plane_stamps);
        // (The tree's changes without those that are only of style: an
        // animation's every frame is one of those, and the stamps above
        // already tell the styles of the rest of the page.)
        page_state = fold(fold(fold(page_state, tab.page_mutations - tab.page_style_mutations), dirty.generation),
            static_cast<double>(tab.layout.page_height));
        page_state = fold(page_state, static_cast<std::uint64_t>(tab.scrolls.size()));
        for (auto const& [element, offset] : tab.scrolls)
            page_state ^= fold(fold(fold(0x5C011u, element), static_cast<double>(offset.x)), static_cast<double>(offset.y));
        std::unordered_set<layout::Fragment const*> all;
        for (Candidate const& candidate : candidates)
            all.insert(candidate.box);
        for (Candidate& candidate : candidates) {
            KeptPlane& kept = candidate.kept;
            std::uint64_t const key = fold(fold(page_state, kept.reach), candidate.element);
            if (kept.probe_key == key)
                continue;
            kept.probe_key = key;
            kept.safe = false;
            kept.clip.reset();
            Rect const reach = kept.reach;
            if (reach.is_empty() || static_cast<long long>(reach.width) * reach.height > 4LL * 1024 * 1024)
                continue;
            // The page where the box goes, painted without it: as it stood
            // when the painter came to the box, and when it was done. The
            // same picture twice: nothing that paints after the box paints
            // there. (The other boxes are painted where they are now: one
            // that paints after this one and over it keeps this one in the
            // bands, and the order the rest paint in is noted.)
            Stopwatch const probing(profile.scroll_paint_ms);
            std::unordered_set<layout::Fragment const*> const alone { candidate.box };
            Bitmap probe(reach.width, reach.height, theme.content_background);
            std::optional<Bitmap> under;
            std::vector<paint::ApartBoxes::Reached> reached;
            paint::ApartBoxes const apart { &alone, &reached, &all, candidate.box, &under };
            paint::paint_page(probe, tab.layout, -static_cast<float>(reach.x), -static_cast<float>(reach.y), &tab.backgrounds, &tab.scrolls,
                nullptr, &tab.shown_apart, paint::FixedBoxes::Without, &apart);
            auto const found = std::find_if(reached.begin(), reached.end(),
                [&](paint::ApartBoxes::Reached const& one) { return one.box == candidate.box; });
            if (found != reached.end() && !found->rounded && under && under->pixels() == probe.pixels()) {
                kept.safe = true;
                if (found->clip)
                    kept.clip = Rect { found->clip->x + reach.x, found->clip->y + reach.y, found->clip->width, found->clip->height };
            }
            for (std::size_t i = 0; i < reached.size(); ++i) {
                for (Candidate& other : candidates) {
                    if (other.box == reached[i].box)
                        other.kept.order = i;
                }
            }
            ++profile.plane_probes;
        }

        // What stands is kept for the next painting, and those apart said.
        std::vector<KeptPlane> next;
        next.reserve(candidates.size());
        for (Candidate& candidate : candidates)
            next.push_back(std::move(candidate.kept));
        kept_planes = std::move(next);
        std::vector<ActivePlane> apart_now;
        Tab& mine = const_cast<Tab&>(tab);
        mine.plane_elements.clear();
        std::uint64_t folded = 0;
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            if (!kept_planes[i].safe)
                continue;
            apart_now.push_back({ &kept_planes[i], candidates[i].box });
            mine.plane_elements.insert(candidates[i].element);
        }
        std::stable_sort(apart_now.begin(), apart_now.end(), [](ActivePlane const& a, ActivePlane const& b) { return a.kept->order < b.kept->order; });
        for (ActivePlane const& one : apart_now)
            folded = fold(folded + 1, one.kept->element);
        planes_fold = folded;
        return apart_now;
    }

    void paint_banded(Tab const& tab, Bitmap& content, int band_width, int view_height, int reach, double now_ms,
        std::vector<ActivePlane> const& planes)
    {
        auto const band_of = [](int row) { return row >= 0 ? row / tall_band_rows : -((-row + tall_band_rows - 1) / tall_band_rows); };
        std::uint64_t const epoch = tall_epoch(tab);
        if (band_width != tall_width) {
            tall_bands.clear();
            tall_width = band_width;
        }
        int const above = std::clamp(tab.scroll_y, 0, 2 * view_height);
        int const below = std::clamp(reach - tab.scroll_y, 0, 4 * view_height);
        int const first = band_of(tab.scroll_y - above);
        int const last = band_of(tab.scroll_y + view_height + below - 1);
        int const view_first = band_of(tab.scroll_y);
        int const view_last = band_of(tab.scroll_y + std::max(1, view_height) - 1);
        std::erase_if(tall_bands, [&](auto const& entry) { return entry.first < first || entry.first > last; });
        refresh_sticky_apart(tab);
        // The boxes shown apart: left out of the bands, each with a number
        // of its own that moves when its style does in more than what the
        // compositor moves it by.
        std::unordered_set<layout::Fragment const*> apart_boxes;
        std::unordered_map<layout::Fragment const*, std::uint64_t> plane_seeds;
        for (ActivePlane const& one : planes) {
            static constexpr std::string_view moved_by[] = { "transforms", "opacity" };
            KeptPlane& kept = *one.kept;
            if (!kept.style_seen || css::first_style_difference_beyond(*kept.style_seen, *one.box->style, moved_by)) {
                ++kept.seed;
                kept.style_seen = std::make_shared<css::ComputedStyle const>(*one.box->style);
            }
            apart_boxes.insert(one.box);
            plane_seeds.emplace(one.box, kept.seed);
        }
        paint::ApartBoxes const planes_apart { &apart_boxes, nullptr, nullptr, nullptr, nullptr };
        paint::ApartBoxes const* const left_out = planes.empty() ? nullptr : &planes_apart;
        paint::BandSignatures const signed_now = [&] {
            Stopwatch const signing(profile.band_sign_ms);
            return paint::band_signatures(tab.layout, tall_band_rows, first, last - first + 1, tab.paint_stamps, sticky_apart, caret_shown(),
                static_cast<float>(tab.scroll_y), planes.empty() ? nullptr : &plane_seeds);
        }();
        tall_apart_signature = signed_now.apart;
        auto const signature_of = [&](int index) { return signed_now.bands[static_cast<std::size_t>(index - first)]; };
        // Paints the bands from..to (inclusive) at once, in one walk of the
        // boxes; the pictures noted when asked (in the view's coordinates).
        auto const paint_bands = [&](int from, int to, bool note_pictures) {
            int const top = from * tall_band_rows;
            int const rows = (to - from + 1) * tall_band_rows;
            Bitmap region(band_width, rows, theme.content_background);
            std::vector<paint::PaintedPicture> pictures;
            paint::paint_page(region, tab.layout, 0, -static_cast<float>(top), &tab.backgrounds, &tab.scrolls,
                note_pictures ? &pictures : nullptr, &tab.shown_apart, paint::FixedBoxes::Without, left_out);
            if (note_pictures) {
                for (paint::PaintedPicture placed : pictures) {
                    placed.rect.y += top - tab.scroll_y;
                    placed.drawn.y += top - tab.scroll_y;
                    active_tab()->painted_pictures.push_back(placed);
                }
            }
            for (int index = from; index <= to; ++index) {
                auto band = std::make_shared<Bitmap>(band_width, tall_band_rows, theme.content_background);
                band->blit(region, 0, -(index - from) * tall_band_rows);
                tall_bands[index] = TallBand { std::move(band), epoch, signature_of(index), now_ms };
            }
        };
        bool const with_videos = !tab.videos_seen.empty() || !tab.video_pipelines.empty() || !tab.shown_apart.empty();
        bool view_current = !with_videos;
        for (int index = view_first; view_current && index <= view_last; ++index) {
            auto const found = tall_bands.find(index);
            view_current = found != tall_bands.end() && found->second.epoch == epoch && found->second.signature == signature_of(index)
                && now_ms - found->second.painted_at < tall_band_trust_ms;
        }
        if (!view_current && with_videos) {
            paint_bands(view_first, view_last, true);
            ++profile.view_band_paints;
        } else if (!view_current) {
            // The view's bands behind, in runs: what is damaged and no more.
            for (int index = view_first; index <= view_last; ++index) {
                auto const found = tall_bands.find(index);
                bool const stale = found == tall_bands.end() || found->second.epoch != epoch || found->second.signature != signature_of(index)
                    || now_ms - found->second.painted_at >= tall_band_trust_ms;
                if (!stale)
                    continue;
                int to = index;
                while (to + 1 <= view_last) {
                    auto const next = tall_bands.find(to + 1);
                    if (next != tall_bands.end() && next->second.epoch == epoch && next->second.signature == signature_of(to + 1)
                        && now_ms - next->second.painted_at < tall_band_trust_ms)
                        break;
                    ++to;
                }
                paint_bands(index, to, false);
                ++profile.view_band_paints;
                index = to;
            }
        } else {
            ++profile.view_band_reuses;
        }
        for (int index = view_first; index <= view_last; ++index)
            content.blit(*tall_bands[index].bitmap, 0, index * tall_band_rows - tab.scroll_y);
        // SASHFOLD_CHECK_PAINT: a view shown from kept bands against the
        // view painted now; any pixel apart is a change nothing said.
        static bool const checked = [] { char const* const value = std::getenv("SASHFOLD_CHECK_PAINT"); return value && *value && *value != '0'; }();
        if (checked && view_current) {
            Bitmap fresh(content.width(), content.height(), theme.content_background);
            paint::paint_page(fresh, tab.layout, 0, -static_cast<float>(tab.scroll_y), &tab.backgrounds, &tab.scrolls, nullptr,
                &tab.shown_apart, paint::FixedBoxes::Without, left_out);
            std::size_t apart = 0;
            int first_x = -1;
            int first_y = -1;
            for (int y = 0; y < fresh.height(); ++y) {
                for (int x = 0; x < fresh.width(); ++x) {
                    if (fresh.pixel(x, y) != content.pixel(x, y)) {
                        ++apart;
                        if (first_y < 0) {
                            first_x = x;
                            first_y = y;
                        }
                    }
                }
            }
            if (apart > 0) {
                Color const was = content.pixel(first_x, first_y);
                Color const now = fresh.pixel(first_x, first_y);
                std::cerr << "paint check: " << apart << " pixels of the kept view differ from a fresh paint, the first at " << first_x << "," << first_y
                          << " (scrolled to " << tab.scroll_y << "): kept " << int(was.r) << "," << int(was.g) << "," << int(was.b) << "," << int(was.a)
                          << " fresh " << int(now.r) << "," << int(now.g) << "," << int(now.b) << "," << int(now.a) << "\n";
                // The first few apart, each where it is, once a run.
                static int told = 0;
                if (told++ == 0) {
                    int listed = 0;
                    for (int y = 0; y < fresh.height() && listed < 24; ++y) {
                        for (int x = 0; x < fresh.width() && listed < 24; ++x) {
                            if (fresh.pixel(x, y) != content.pixel(x, y)) {
                                ++listed;
                                std::cerr << "  " << x << "," << y << " kept " << int(content.pixel(x, y).r) << " fresh " << int(fresh.pixel(x, y).r) << "\n";
                            }
                        }
                    }
                }
            }
        }
        // The rest, nearest the view first, in runs of up to four bands,
        // for as long as the budget lasts — a turn that painted the view
        // paints one run at most.
        Stopwatch const painting_apart(profile.scroll_paint_ms);
        auto const started = std::chrono::steady_clock::now();
        auto const behind = [&](int index) {
            auto const found = tall_bands.find(index);
            return found == tall_bands.end() || found->second.epoch != epoch || found->second.signature != signature_of(index);
        };
        tall_pending = false;
        int runs = 0;
        for (int distance = 1; distance <= std::max(view_first - first, last - view_last); ++distance) {
            for (int const index : { view_last + distance, view_first - distance }) {
                if (index < first || index > last || !behind(index))
                    continue;
                double const spent = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
                if ((runs > 0 && (spent >= 6 || !view_current)) || runs >= 4) {
                    tall_pending = true;
                    continue;
                }
                // A run away from the view: this band and its behind
                // neighbors further out.
                int from = index;
                int to = index;
                if (index > view_last) {
                    while (to + 1 <= last && to - from < 3 && behind(to + 1))
                        ++to;
                } else {
                    while (from - 1 >= first && to - from < 3 && behind(from - 1))
                        --from;
                }
                paint_bands(from, to, false);
                ++profile.scroll_strip_paints;
                ++runs;
            }
        }
        // The boxes shown apart: each one's picture, painted when what it
        // shows changed — its motion changes nothing of it — then drawn
        // into the page's own picture where the page's frame has it, and
        // said for the window with where it will be.
        painted_planes.clear();
        for (ActivePlane const& one : planes) {
            KeptPlane& kept = *one.kept;
            auto const signature = signed_now.planes.find(one.box);
            std::uint64_t const now_signed = signature == signed_now.planes.end() ? 0 : signature->second;
            if (!kept.picture || kept.signature != now_signed || kept.epoch != epoch) {
                kept.picture.reset();
                if (std::optional<paint::PaintedPlane> const plane = paint::paint_plane(tab.layout, *one.box, &tab.backgrounds, &tab.scrolls)) {
                    kept.picture = plane->picture;
                    kept.offset_x = static_cast<double>(plane->x) - static_cast<double>(one.box->x);
                    kept.offset_y = static_cast<double>(plane->y) - static_cast<double>(one.box->y);
                    ++profile.plane_paints;
                }
                kept.signature = now_signed;
                kept.epoch = epoch;
            }
            if (!kept.picture || !kept.motion)
                continue;
            std::array<double, 9> to_page {};
            float opacity = 1;
            if (plane_at(*kept.motion, planes_frame_ms, to_page, opacity)) {
                std::optional<Rect> const held = content.clip();
                if (kept.clip)
                    content.set_clip(Rect { kept.clip->x, kept.clip->y - tab.scroll_y, kept.clip->width, kept.clip->height });
                content.draw_transformed(*kept.picture,
                    planes_joined(plane_moved(0, -static_cast<double>(tab.scroll_y)), planes_joined(to_page, plane_moved(kept.offset_x, kept.offset_y))),
                    opacity);
                content.set_clip(held);
            }
            painted_planes.push_back({ kept.picture, kept.offset_x, kept.offset_y, kept.motion, kept.clip });
        }
        if (!painted_planes.empty())
            ++profile.paints_with_planes;
    }

    // The page in front as layers, where paint_below would have drawn it
    // into the frame: the same pictures in the same order.
    void add_page_layers(ChromeLayout const& c, Tab const* const tab)
    {
        if (c.content.is_empty())
            return;
        auto const add = [&](std::shared_ptr<Bitmap const> picture, int x, int y, bool blend) {
            gpu::Layer layer;
            layer.picture = std::move(picture);
            layer.x = x;
            layer.y = y;
            layer.clip = c.content;
            layer.blend = blend;
            plan.layers.push_back(std::move(layer));
        };
        gpu::Layer under;
        under.clip = c.content;
        under.color = theme.content_background;
        plan.layers.push_back(under);
        if (!tab || !tab->engine)
            return;
        std::optional<int> const moved_to = scrolled_to();
        bool const no_patches = !shown_patches || shown_patches->empty();
        // The time the page's planes are shown at in this frame, whichever
        // way the page is drawn (one drawn as one picture has them in it).
        std::optional<double> const planes_at = planes_time();
        planes_shown_at = planes_at;
        if (moved_to || (shown_scroll && shown_scroll->in_parts && !shown_scroll->bands.empty() && scroll_current && no_patches)) {
            // The page's bands where the page stands — or, while its
            // thread has not caught up with the wheel, where the wheel has
            // taken it — under what it painted over them, its fixed boxes
            // and the scroll bar's thumb: the bands the GPU already holds
            // are sent nothing.
            int const at = moved_to.value_or(shown_scroll->scroll_y);
            for (auto const& [top, band] : shown_scroll->bands) {
                int const y = c.content.y + top - at;
                if (y < c.content.bottom() && y + band->height() > c.content.y)
                    add(band, c.content.x, y, false);
            }
            // The boxes an animation moves, over the bands in the order they
            // paint, each where its motion has it now.
            if (planes_at) {
                for (ShownPlane const& shown : shown_scroll->planes) {
                    std::array<double, 9> to_page {};
                    float opacity = 1;
                    if (!shown.picture || !shown.motion || !plane_at(*shown.motion, *planes_at, to_page, opacity))
                        continue;
                    gpu::Layer layer;
                    layer.picture = shown.picture;
                    layer.transform = planes_joined(plane_moved(c.content.x, static_cast<double>(c.content.y) - at),
                        planes_joined(to_page, plane_moved(shown.offset_x, shown.offset_y)));
                    layer.opacity = opacity;
                    layer.clip = c.content;
                    if (shown.clip) {
                        Rect const through { c.content.x + shown.clip->x, c.content.y + shown.clip->y - at, shown.clip->width, shown.clip->height };
                        int const x0 = std::max(through.x, c.content.x);
                        int const y0 = std::max(through.y, c.content.y);
                        layer.clip = Rect { x0, y0, std::min(through.right(), c.content.right()) - x0, std::min(through.bottom(), c.content.bottom()) - y0 };
                    }
                    if (!layer.clip.is_empty())
                        plan.layers.push_back(std::move(layer));
                }
            }
            if (shown_scroll->over)
                add(shown_scroll->over, c.content.x + shown_scroll->over_rect.x, c.content.y + shown_scroll->over_rect.y + shown_scroll->scroll_y - at, true);
            if (shown_scroll->fixed)
                add(shown_scroll->fixed, c.content.x, c.content.y, true);
            if (shown_scroll->thumb)
                add(shown_scroll->thumb, c.content.x + shown_scroll->thumb_rect.x, c.content.y + shown_scroll->thumb_rect.y, true);
        } else if (shown_picture) {
            // A video left to the compositor goes under the page's picture,
            // which is open where the video shows: black, then the frame
            // scaled into its rectangle, both kept to the video's place.
            bool beneath = false;
            if (shown_patches) {
                for (PicturePatch const& patch : *shown_patches) {
                    if (patch.bitmap)
                        continue;
                    int const x0 = std::max(c.content.x + patch.rect.x, c.content.x);
                    int const y0 = std::max(c.content.y + patch.rect.y, c.content.y);
                    Rect const place { x0, y0, std::min(c.content.x + patch.rect.right(), c.content.right()) - x0,
                        std::min(c.content.y + patch.rect.bottom(), c.content.bottom()) - y0 };
                    if (place.is_empty())
                        continue;
                    beneath = true;
                    gpu::Layer black;
                    black.clip = place;
                    black.color = Color::rgb(0, 0, 0);
                    plan.layers.push_back(black);
                    if (patch.frame || patch.decoded) {
                        gpu::Layer video;
                        video.picture = patch.frame;
                        video.yuv = patch.decoded;
                        video.dest = Rect { c.content.x + patch.drawn.x, c.content.y + patch.drawn.y, patch.drawn.width, patch.drawn.height };
                        video.clip = place;
                        plan.layers.push_back(std::move(video));
                    }
                }
            }
            add(shown_picture, c.content.x, c.content.y, beneath);
            if (shown_patches) {
                for (PicturePatch const& patch : *shown_patches) {
                    if (patch.bitmap)
                        add(patch.bitmap, c.content.x + patch.rect.x, c.content.y + patch.rect.y, false);
                }
            }
        }
    }

    // The frame, already painted, as a plan.
    void make_plan()
    {
        plan.width = frame.width();
        plan.height = frame.height();
        plan.background = theme.chrome_background;
        plan.layers.clear();
        if (!frame_layer || frame_layer.get() != &frame)
            frame_layer = std::shared_ptr<Bitmap const>(std::shared_ptr<void>(), &frame);
        bool const open = page_in_layers();
        if (open)
            add_page_layers(layout_chrome(), active_tab());
        gpu::Layer shell;
        shell.picture = frame_layer;
        shell.clip = Rect { 0, 0, frame.width(), frame.height() };
        shell.blend = open;
        shell.version = frame_version;
        if (!frame_changed_whole)
            shell.changed = frame_changed;
        plan.layers.push_back(std::move(shell));
        frame_changed_whole = false;
        frame_changed = Rect {};
    }

    void paint_below(ChromeLayout const& c, Tab const* const tab)
    {
        Theme const& t = theme;

        // Content. (A page's picture that covers its part of the window
        // needs nothing painted under it.)
        Bitmap const* const picture = pages_in_engines && tab && tab->engine ? shown_picture.get() : nullptr;
        if (page_in_layers()) {
            // The page's place is left open: its pictures are layers under
            // this frame (add_page_layers), and what the shell lays over
            // the page below is laid over nothing.
            frame.punch(c.content);
        } else if (!picture || picture->width() < c.content.width || picture->height() < c.content.height)
            frame.fill_rect(c.content, t.content_background);
        if (page_in_layers()) {
        } else if (pages_in_engines) {
            // The page as its engine last painted it, into the page's part
            // of the window and no further.
            std::optional<int> const moved_to = tab && tab->engine ? scrolled_to() : std::nullopt;
            if (moved_to && !c.content.is_empty()) {
                // The page's thread has not caught up with the wheel: its
                // taller picture, moved to where the wheel has taken the
                // page, under its fixed boxes.
                frame.set_clip(c.content);
                frame.fill_rect(c.content, t.content_background);
                for (auto const& [top, band] : shown_scroll->bands)
                    frame.blit(*band, c.content.x, c.content.y + top - *moved_to);
                if (shown_scroll->fixed)
                    frame.draw(*shown_scroll->fixed, c.content.x, c.content.y);
                if (shown_scroll->thumb)
                    frame.draw(*shown_scroll->thumb, c.content.x + shown_scroll->thumb_rect.x, c.content.y + shown_scroll->thumb_rect.y);
                frame.set_clip(std::nullopt);
            } else if (tab && tab->engine && shown_picture && !c.content.is_empty()) {
                frame.set_clip(c.content);
                frame.blit(*shown_picture, c.content.x, c.content.y);
                if (shown_patches)
                    put_patches(frame, *shown_patches, c.content.x, c.content.y, shown_picture.get());
                frame.set_clip(std::nullopt);
            }
        } else if (tab && tab->document && !c.content.is_empty()) {
            Bitmap content(c.content.width, c.content.height, t.content_background);
            paint::CaretsShown const carets(caret_shown());
            // An engine's page is painted taller than its part of the
            // window, above and below as far as the page can go, and
            // without its fixed boxes, which go on a layer of their own: the
            // window scrolls the two itself while this thread is busy. The
            // part in view is taken from the middle, and what is drawn over
            // the page below goes back into it.
            int const reach = max_scroll(*tab);
            // An engine's page is painted in bands kept around the view,
            // above and below as far as the page can go, without its fixed
            // boxes, which go on a layer of their own: the window scrolls
            // the two itself while this thread is busy (paint_banded).
            double const now_ms = script_now();
            paint::FixedApart const fixed_kind = engine_self != nullptr && active_tab() == tab
                ? paint::fixed_apart(tab->layout) : paint::FixedApart::None;
            // Fixed boxes tangled with the page (something else paints over
            // one) cannot stay still apart from it: no picture to scroll.
            bool const scrolls_apart = engine_self != nullptr && active_tab() == tab && fixed_kind != paint::FixedApart::Tangled;
            if (!scrolls_apart) {
                tall_bands.clear();
                tall_pending = false;
                if (fixed_kind == paint::FixedApart::Tangled)
                    painted_scroll.reset();
            }
            if (scrolls_apart) {
                // The boxes an animation moves are shown apart, where the
                // window draws layers and has no video's place to keep open
                // (a page with one is shown as one picture).
                std::vector<ActivePlane> planes;
                bool const with_videos = !tab->videos_seen.empty() || !tab->video_pipelines.empty() || !tab->shown_apart.empty();
                if (in_layers && !with_videos) {
                    planes = refresh_planes(*tab);
                    css::DocumentAnimations const* const animations = css::DocumentAnimations::find(*tab->document);
                    planes_frame_ms = animations && animations->now && animations->clock_origin ? *animations->clock_origin + *animations->now : now_ms;
                } else if (!kept_planes.empty() || planes_fold != 0) {
                    kept_planes.clear();
                    planes_fold = 0;
                    const_cast<Tab&>(*tab).plane_elements.clear();
                }
                paint_banded(*tab, content, c.content.width, c.content.height, reach, now_ms, planes);
            } else {
                paint::paint_page(content, tab->layout, 0, -static_cast<float>(tab->scroll_y),
                    &tab->backgrounds, &tab->scrolls, &active_tab()->painted_pictures, &tab->shown_apart);
            }
            // What is painted over the page from here on — the find bar's
            // matches, the selection, carets, hints — goes into a picture
            // of its own where the shell draws layers, made at the first
            // thing painted, so the bands under it are shown as they are.
            std::optional<Bitmap> over;
            auto const top = [&]() -> Bitmap& {
                if (!in_layers || !scrolls_apart)
                    return content;
                if (!over)
                    over.emplace(c.content.width, c.content.height, Color::rgba(0, 0, 0, 0));
                return *over;
            };
            // The find bar's matches, the current one stronger; then the
            // selection over them, all as translucent bands.
            if (find_open) {
                for (std::size_t m = 0; m < tab->matches.size(); ++m) {
                    Match const& match = tab->matches[m];
                    paint_bands(top(), *tab, match.start, match.end,
                        m == tab->current_match ? t.find_current : t.find_highlight);
                }
            }
            if (Tab* const front = active_tab(); front == tab)
                pull_selection(*front);
            if (tab->selection && !tab->selection_frame) { // a frame's is in the frame's picture
                auto const [start, end] = ordered(*tab->selection);
                paint_bands(top(), *tab, start, end, t.selection, true);
            }
            // The caret in an editing host with the focus.
            if (Tab* const front = active_tab(); front == tab) {
                if (std::optional<EditingFocus> const editing = editing_focus(*front)) {
                    std::optional<bindings::Realm::SelectionPoints> const points = editing->realm->selection();
                    std::optional<EditingSurface> const surface = surface_of(*front, editing->frame);
                    // On the page: the document's own coordinates moved to
                    // where its frame is, then up by the page's scrolling.
                    float const ox = surface ? surface->x : 0;
                    float const oy = (surface ? surface->y : 0) - static_cast<float>(tab->scroll_y);
                    // Its misspelled words, each with the red wave.
                    const_cast<Impl*>(this)->refresh_editor_spelling(*front);
                    if (surface) {
                        for (Tab::EditorMisspelling const& wrong : front->editor_misspelled) {
                            std::optional<TextPosition> const from = text_position_of(*surface->runs, *wrong.node, wrong.from);
                            std::optional<TextPosition> const to = text_position_of(*surface->runs, *wrong.node, wrong.to);
                            if (from && to)
                                paint_waves(top(), *surface->runs, *from, *to, ox, -oy, scale);
                        }
                    }
                    // The composing text, underlined as every system draws it.
                    if (std::optional<bindings::Realm::CompositionSpan> const span = editing->realm->composition_span(); span && surface) {
                        std::optional<TextPosition> const from = text_position_of(*surface->runs, *span->node, span->start);
                        std::optional<TextPosition> const to = text_position_of(*surface->runs, *span->node, span->end);
                        std::optional<CaretBox> const box = caret_box(*surface, *span->node, span->end);
                        if (from && to)
                            paint_underlines(top(), *surface->runs, *from, *to, box ? box->color : Color::rgb(0, 0, 0), ox, -oy,
                                std::max(1, static_cast<int>(std::lround(scale))));
                    }
                    if (points && surface && points->anchor == points->focus && points->anchor_offset == points->focus_offset && caret_shown()) {
                        if (std::optional<CaretBox> const box = caret_box(*surface, *points->focus, points->focus_offset)) {
                            int const caret_width = std::max(1, static_cast<int>(std::lround(scale)));
                            top().fill_rect(Rect { static_cast<int>(std::lround(box->x + ox)), static_cast<int>(std::lround(box->top + oy)), caret_width,
                                                  std::max(1, static_cast<int>(std::lround(box->height))) },
                                box->color);
                        }
                    }
                }
            }
            // A drag: where an editor would take the drop, its caret; and what
            // is dragged, beside the pointer.
            if (drag_op && active_tab() == tab) {
                ChromeLayout const chrome = layout_chrome();
                if (drag_op->drop_field) {
                    if (std::optional<Rect> const drop_caret = const_cast<Impl*>(this)->field_caret_rect(const_cast<Tab&>(*tab), *drag_op->drop_field, drag_op->drop_index)) {
                        int const caret_width = std::max(2, static_cast<int>(std::lround(2 * scale)));
                        top().fill_rect(Rect { drop_caret->x - chrome.content.x, drop_caret->y - chrome.content.y, caret_width, drop_caret->height },
                            Color::rgb(0x1a, 0x1a, 0x1a));
                    }
                }
                if (drag_op->drop_point && drag_op->drop_host) {
                    dom::Element const* const container = &drag_op->drop_host->document() == tab->document.get()
                        ? nullptr
                        : frame_holding_in(tab->frames, drag_op->drop_host->document());
                    if (std::optional<EditingSurface> const surface = surface_of(const_cast<Tab&>(*tab), container)) {
                        if (std::optional<CaretBox> const box = caret_box(*surface, *drag_op->drop_point->first, drag_op->drop_point->second)) {
                            int const caret_width = std::max(2, static_cast<int>(std::lround(2 * scale)));
                            top().fill_rect(Rect { static_cast<int>(std::lround(surface->x + box->x)),
                                                  static_cast<int>(std::lround(surface->y + box->top)) - tab->scroll_y, caret_width,
                                                  std::max(1, static_cast<int>(std::lround(box->height))) },
                                box->color);
                        }
                    }
                }
                if (!drag_op->label.empty()) {
                    float const size = t.tab_font_size;
                    std::string first_line = drag_op->label.substr(0, drag_op->label.find('\n'));
                    std::u32string label = decode_utf8(first_line);
                    if (label.size() > 40)
                        label = label.substr(0, 39) + U'…';
                    int const label_width = static_cast<int>(text_width(label, size) + 0.5f) + 12;
                    int const label_height = static_cast<int>(size + 0.5f) + 8;
                    int const offset = static_cast<int>(std::lround(14 * scale));
                    Rect const box { mouse_x - chrome.content.x + offset, mouse_y - chrome.content.y + offset, label_width, label_height };
                    top().fill_round_rect(box, 4, Color::rgba(0x20, 0x22, 0x26, 0xc8));
                    draw_text(top(), label, static_cast<float>(box.x + 6), centered_baseline(box, size), size, Color::rgb(0xf2, 0xf2, 0xf2), true);
                }
            }
            if (hints_active) {
                // The labels still possible, each at its link's top-left.
                float const size = t.tab_font_size;
                for (Hint const& hint : hints) {
                    if (hint.label.compare(0, hint_typed.size(), hint_typed) != 0)
                        continue;
                    std::u32string const label = decode_utf8(hint.label);
                    int const label_width = static_cast<int>(text_width(label, size) + 0.5f) + 6;
                    int const label_height = static_cast<int>(size + 0.5f) + 4;
                    Rect const box { static_cast<int>(hint.x + 0.5f),
                        static_cast<int>(hint.y - static_cast<float>(tab->scroll_y) + 0.5f) - 2,
                        label_width, label_height };
                    top().fill_round_rect(box, 3, t.hint_background);
                    draw_text(top(), label, static_cast<float>(box.x + 3), centered_baseline(box, size),
                        size, t.hint_text, true);
                }
            }
            if (devtools_open && tab->inspected) {
                // The inspected element's box, or the runs of an inline one.
                if (dom::Element const* const element = element_of(tab->inspected)) {
                    if (layout::Fragment const* const box = fragment_for(tab->layout.root, element)) {
                        top().fill_rect(Rect { static_cast<int>(box->x + 0.5f),
                                              static_cast<int>(box->y - static_cast<float>(tab->scroll_y) + 0.5f),
                                              static_cast<int>(box->width + 0.5f),
                                              static_cast<int>(box->height + 0.5f) },
                            t.selection);
                    } else {
                        for (std::size_t i = 0; i < tab->runs.size(); ++i) {
                            layout::TextRun const& run = *tab->runs[i];
                            bool inside = false;
                            for (dom::Node const* node = run.element; node; node = node->parent()) {
                                if (node == element) {
                                    inside = true;
                                    break;
                                }
                            }
                            if (inside)
                                paint_bands(top(), *tab, TextPosition { i, 0 },
                                    TextPosition { i, run.text.size() }, t.selection);
                        }
                    }
                }
            }
            int const page_height = static_cast<int>(tab->layout.page_height + 0.5f);
            std::optional<Rect> thumb_rect;
            Color thumb_paint;
            if (page_height > c.content.height && reader_scrolls(tab->layout)) {
                int const track = c.content.height;
                int const thumb = std::max(20, static_cast<int>(
                    static_cast<long long>(track) * c.content.height / page_height));
                int const travel = std::max(0, track - thumb);
                int const scroll_range = max_scroll(*tab);
                int const thumb_y = scroll_range > 0
                    ? static_cast<int>(static_cast<long long>(travel) * tab->scroll_y / scroll_range)
                    : 0;
                Color const thumb_color = Color::rgba(t.chrome_text_muted.r, t.chrome_text_muted.g,
                    t.chrome_text_muted.b, 140);
                thumb_rect = Rect { c.content.width - 8, thumb_y + 2, 5, thumb - 4 };
                thumb_paint = thumb_color;
                if (!scrolls_apart)
                    content.fill_round_rect(*thumb_rect, 2, thumb_color);
            }
            if (scrolls_apart) {
                // The fixed boxes and the scroll bar's thumb stay where they
                // are while the page moves under them. The fixed boxes are
                // painted again only when the page's content changed.
                std::shared_ptr<Bitmap const> fixed;
                bool const thumb_apart = in_layers && thumb_rect;
                if (fixed_kind == paint::FixedApart::Apart || thumb_rect) {
                    Stopwatch const painting_apart(profile.scroll_paint_ms);
                    if (fixed_kind == paint::FixedApart::Apart
                        && (!fixed_boxes || fixed_boxes_generation != tall_epoch(*tab) || fixed_boxes_signature != tall_apart_signature
                            || fixed_boxes->width() != c.content.width
                            || fixed_boxes->height() != c.content.height)) {
                        auto painted = std::make_shared<Bitmap>(c.content.width, c.content.height, Color::rgba(0, 0, 0, 0));
                        paint::paint_page(*painted, tab->layout, 0, -static_cast<float>(tab->scroll_y), &tab->backgrounds,
                            &tab->scrolls, nullptr, &tab->shown_apart, paint::FixedBoxes::Only);
                        // Painted the same as before, the picture there is
                        // is kept: whoever holds what it made of it — a
                        // texture — keeps that too.
                        if (!fixed_boxes || fixed_boxes->width() != painted->width() || fixed_boxes->height() != painted->height()
                            || fixed_boxes->pixels() != painted->pixels())
                            fixed_boxes = std::move(painted);
                        fixed_boxes_generation = tall_epoch(*tab);
                        fixed_boxes_signature = tall_apart_signature;
                    }
                    if (thumb_apart) {
                        // The fixed boxes as they were painted, for as long
                        // as they stand; the thumb is a picture of its own.
                        if (fixed_kind == paint::FixedApart::Apart)
                            fixed = fixed_boxes;
                        if (!thumb_picture || thumb_picture->width() != thumb_rect->width || thumb_picture->height() != thumb_rect->height
                            || !(thumb_picture_color == thumb_paint)) {
                            auto drawn = std::make_shared<Bitmap>(thumb_rect->width, thumb_rect->height, Color::rgba(0, 0, 0, 0));
                            drawn->fill_round_rect(Rect { 0, 0, thumb_rect->width, thumb_rect->height }, 2, thumb_paint);
                            thumb_picture = std::move(drawn);
                            thumb_picture_color = thumb_paint;
                        }
                    } else {
                        std::shared_ptr<Bitmap> with_thumb;
                        if (fixed_kind == paint::FixedApart::Apart)
                            with_thumb = std::make_shared<Bitmap>(*fixed_boxes);
                        else
                            with_thumb = std::make_shared<Bitmap>(c.content.width, c.content.height, Color::rgba(0, 0, 0, 0));
                        if (thumb_rect)
                            with_thumb->fill_round_rect(*thumb_rect, 2, thumb_paint);
                        fixed = std::move(with_thumb);
                    }
                }
                // Into the page's own picture in the order the layers lie:
                // what was painted over the page, its fixed boxes, the thumb.
                if (over)
                    content.draw(*over, 0, 0);
                if (fixed)
                    content.draw(*fixed, 0, 0);
                if (thumb_apart)
                    content.draw(*thumb_picture, thumb_rect->x, thumb_rect->y);
                auto scrolled = std::make_shared<ScrollPicture>();
                for (auto const& [index, band] : tall_bands)
                    scrolled->bands.emplace_back(index * tall_band_rows, band.bitmap);
                scrolled->fixed = std::move(fixed);
                scrolled->in_parts = in_layers;
                scrolled->planes = painted_planes;
                scrolled->frame_ms = planes_frame_ms;
                if (over) {
                    // Cut to what was painted: a caret in a field is a few
                    // pixels of the view, and they are all that is kept.
                    std::vector<std::uint8_t> const& pixels = over->pixels();
                    int const w = over->width();
                    int const h = over->height();
                    int x_first = w, x_last = -1, y_first = h, y_last = -1;
                    for (int y = 0; y < h; ++y) {
                        std::uint8_t const* const row = pixels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u;
                        int first = -1, last = -1;
                        for (int x = 0; x < w; ++x) {
                            if (row[static_cast<std::size_t>(x) * 4u + 3] != 0) {
                                if (first < 0)
                                    first = x;
                                last = x;
                            }
                        }
                        if (first < 0)
                            continue;
                        x_first = std::min(x_first, first);
                        x_last = std::max(x_last, last);
                        y_first = std::min(y_first, y);
                        y_last = y;
                    }
                    if (x_last >= x_first) {
                        Rect const painted { x_first, y_first, x_last - x_first + 1, y_last - y_first + 1 };
                        if (painted.width == w && painted.height == h) {
                            scrolled->over = std::make_shared<Bitmap const>(std::move(*over));
                        } else {
                            std::vector<std::uint8_t> cut(static_cast<std::size_t>(painted.width) * static_cast<std::size_t>(painted.height) * 4u);
                            for (int y = 0; y < painted.height; ++y) {
                                std::size_t const from = (static_cast<std::size_t>(painted.y + y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(painted.x)) * 4u;
                                std::memcpy(cut.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(painted.width) * 4u, pixels.data() + from,
                                    static_cast<std::size_t>(painted.width) * 4u);
                            }
                            scrolled->over = std::make_shared<Bitmap const>(painted.width, painted.height, std::move(cut));
                        }
                        scrolled->over_rect = painted;
                    }
                }
                if (thumb_apart) {
                    scrolled->thumb = thumb_picture;
                    scrolled->thumb_rect = *thumb_rect;
                }
                scrolled->origin_y = scrolled->bands.empty() ? tab->scroll_y : scrolled->bands.front().first;
                scrolled->scroll_y = tab->scroll_y;
                scrolled->max_scroll = reach;
                scrolled->wheels_applied = wheels_applied;
                wheel_regions(*tab, scrolled->wheel_regions, scrolled->wheel_everywhere);
                painted_scroll = std::move(scrolled);
            }
            frame.blit(content, c.content.x, c.content.y);
        }

        // Devtools panel: the tree on the left, the inspected element's box
        // and style on the right.
        if (devtools_open && !pages_in_engines) {
            frame.fill_rect(c.devtools, t.chrome_background);
            frame.fill_rect(Rect { 0, c.devtools.y, width, t.border_width }, t.chrome_border);
            frame.fill_rect(Rect { c.devtools_styles.x - t.padding, c.devtools.y, t.border_width,
                                c.devtools.height },
                t.chrome_border);
            float const size = t.status_font_size;
            if (tab && tab->document) {
                std::vector<TreeLine> lines;
                build_tree(*tab->document, 0, lines);
                int const visible = std::max(0, c.devtools_tree.height / tree_line_height);
                for (int i = 0; i < visible; ++i) {
                    auto const index = static_cast<std::size_t>(tab->tree_scroll + i);
                    if (index >= lines.size())
                        break;
                    TreeLine const& line = lines[index];
                    Rect const row { c.devtools_tree.x, c.devtools_tree.y + i * tree_line_height,
                        c.devtools_tree.width, tree_line_height };
                    if (line.node == tab->inspected)
                        frame.fill_rect(row, t.tab_active_background);
                    float const x = static_cast<float>(row.x + t.padding + line.depth * 12);
                    float const room = static_cast<float>(row.right() - t.padding) - x;
                    draw_text(frame, ellipsize(decode_utf8(line.text), room, size), x,
                        centered_baseline(row, size), size,
                        line.node->is_element() ? t.chrome_text : t.chrome_text_muted);
                }
                std::vector<std::string> const details = style_lines(*tab);
                for (std::size_t i = 0; i < details.size(); ++i) {
                    Rect const row { c.devtools_styles.x,
                        c.devtools_styles.y + static_cast<int>(i) * tree_line_height,
                        c.devtools_styles.width, tree_line_height };
                    if (row.bottom() > c.devtools.bottom())
                        break;
                    draw_text(frame,
                        ellipsize(decode_utf8(details[i]), static_cast<float>(row.width - t.padding), size),
                        static_cast<float>(row.x), centered_baseline(row, size), size,
                        i == 0 ? t.chrome_text : t.chrome_text_muted);
                }
            }
        }

        // The command palette, over the page: the query box and the
        // commands the query leaves, the highlighted one marked.
        if (palette_open && !c.palette.is_empty()) {
            frame.fill_round_box(c.palette, t.address_corner_radius, t.border_width, t.popup_border, t.popup_background);
            frame.fill_round_box(c.palette_box, t.address_corner_radius, t.border_width, t.address_border_focus,
                t.address_background_focus);
            Rect const box_inner { c.palette_box.x + t.border_width, c.palette_box.y + t.border_width,
                c.palette_box.width - 2 * t.border_width, c.palette_box.height - 2 * t.border_width };
            Rect const box_text { box_inner.x + t.padding, box_inner.y, std::max(0, box_inner.width - 2 * t.padding), box_inner.height };
            if (!box_text.is_empty()) {
                frame.set_clip(box_text); // onto the box itself, as the address bar's text is
                std::u32string const query = decode_utf8(palette_query);
                std::size_t const caret_index = decode_utf8(palette_query.substr(0, palette_caret)).size();
                Rect const local { 0, 0, box_text.width, box_text.height };
                float const baseline = static_cast<float>(box_text.y) + centered_baseline(local, t.font_size);
                float const left = static_cast<float>(box_text.x);
                if (palette_select_all && !query.empty())
                    frame.fill_rect(Rect { box_text.x, box_text.y + 2, static_cast<int>(text_width(query, t.font_size) + 0.5f), box_text.height - 4 }, t.address_selection);
                if (query.empty())
                    draw_text(frame, U"Type a command", left, baseline, t.font_size, t.chrome_text_muted);
                else
                    draw_text(frame, ellipsize(query, static_cast<float>(box_text.width), t.font_size), left, baseline, t.font_size,
                        palette_select_all ? t.address_selection_text : t.address_text_focus);
                int const caret_x = static_cast<int>(text_width_to(query, caret_index, t.font_size) + 0.5f);
                if (caret_shown())
                    frame.fill_rect(Rect { box_text.x + caret_x, box_text.y + 4, 1, box_text.height - 8 }, t.accent);
                frame.set_clip(std::nullopt);
            }
            std::size_t const first = palette_first_shown();
            for (std::size_t i = 0; i < c.palette_rows.size(); ++i) {
                Rect const row = c.palette_rows[i];
                std::size_t const match = first + i;
                if (match >= palette_matches.size())
                    break;
                bool const selected = match == palette_index;
                if (selected) {
                    frame.fill_round_rect(row, t.button_corner_radius, t.popup_highlight);
                    frame.fill_rect(Rect { row.x, row.y + 4, std::max(2, t.border_width * 3), row.height - 8 }, t.accent);
                }
                std::u32string const label = ellipsize(decode_utf8(palette_commands[palette_matches[match]].label),
                    static_cast<float>(row.width - 3 * t.padding), t.font_size);
                draw_text(frame, label, static_cast<float>(row.x + 2 * t.padding), centered_baseline(row, t.font_size),
                    t.font_size, selected ? t.popup_highlight_text : t.popup_text_muted);
            }
            if (palette_matches.empty()) {
                Rect const row { c.palette.x + t.padding, c.palette_box.bottom() + t.padding, c.palette.width - 2 * t.padding,
                    static_cast<int>(t.font_size * 2) };
                draw_text(frame, U"No command matches", static_cast<float>(row.x + 2 * t.padding),
                    centered_baseline(row, t.font_size), t.font_size, t.popup_text_muted);
            }
        }

        // What the shell has to say, over the page's bottom left corner: a
        // box bordered along its top and its right, the corner between them
        // round — a bordered box hung a corner's width past the window's
        // left and the content's foot, and shown through its own rectangle.
        if (!c.status.is_empty()) {
            int const r = t.button_corner_radius;
            frame.set_clip(c.status);
            frame.fill_round_box(Rect { c.status.x - r, c.status.y, c.status.width + r, c.status.height + r }, r,
                t.border_width, t.chrome_border, t.status_background);
            std::u32string const status = ellipsize(decode_utf8(status_text()),
                static_cast<float>(c.status.width - 2 * t.padding), t.status_font_size);
            draw_text(frame, status, static_cast<float>(c.status.x + t.padding),
                centered_baseline(c.status, t.status_font_size), t.status_font_size, t.status_text);
            frame.set_clip(std::nullopt);
        }

        // A security key's sheet, under the toolbar over its tab's page.
        if (front_key_sheet())
            key_sheet.paint(frame);
        if (key_settings_up())
            key_settings.paint(frame);
        paint_menus(c);
        // The window's own file chooser, over everything (it is modal).
        if (builtin_chooser) {
            builtin_chooser->layout(c.content, chooser_look());
            builtin_chooser->paint(frame);
        }

        dirty = false;
        header_dirty = false;
        content_dirty = false;
        content_whole = false;
    }

    // The open menus, over everything else: a bordered box each, a row an
    // item — its check mark, its label, and at the right end its shortcut
    // or the mark of a submenu — the highlighted row lit, an item that
    // cannot be chosen dimmed, a separator a line.
    void paint_menus(ChromeLayout const& c)
    {
        Theme const& t = theme;
        float const advance = text_width(U"0", t.font_size); // the room between a menu's columns, as it is laid out
        for (std::size_t l = 0; l < c.menus.size() && l < menus.size(); ++l) {
            MenuBox const& box = c.menus[l];
            MenuLevel const& level = menus[l];
            frame.fill_round_box(box.box, t.button_corner_radius, t.border_width, t.popup_border, t.popup_background);
            bool any_checked = false;
            for (MenuItem const& item : level.items)
                any_checked = any_checked || item.checked;
            for (std::size_t i = 0; i < box.rows.size() && i < level.items.size(); ++i) {
                MenuItem const& item = level.items[i];
                Rect const row = box.rows[i];
                if (item.separator()) {
                    frame.fill_rect(Rect { row.x + t.padding, row.y + row.height / 2,
                                        std::max(0, row.width - 2 * t.padding), t.border_width },
                        t.popup_border);
                    continue;
                }
                bool const lit = level.highlighted == i && item.choosable();
                if (lit)
                    frame.fill_round_rect(row, t.button_corner_radius, t.popup_highlight);
                Color const color = !item.enabled ? t.popup_disabled_text : lit ? t.popup_highlight_text : t.popup_text;
                float const baseline = centered_baseline(row, t.font_size);
                float x = static_cast<float>(row.x + 2 * t.padding);
                float right = static_cast<float>(row.right() - 2 * t.padding);
                if (any_checked) {
                    if (item.checked)
                        draw_text(frame, std::u32string_view(&glyph_check, 1), x, baseline, t.font_size, color);
                    x += 2 * advance;
                }
                if (!item.children.empty()) {
                    draw_text(frame, std::u32string_view(&glyph_submenu, 1), right - advance, baseline, t.font_size, color);
                    right -= 2 * advance;
                } else if (!item.shortcut.empty()) {
                    std::u32string const shortcut = decode_utf8(item.shortcut);
                    float const shortcut_x = right - text_width(shortcut, t.font_size);
                    draw_text(frame, shortcut, shortcut_x, baseline, t.font_size,
                        item.enabled ? t.popup_text_muted : t.popup_disabled_text);
                    right = shortcut_x - advance;
                }
                draw_text(frame, ellipsize(decode_utf8(item.label), right - x, t.font_size), x, baseline,
                    t.font_size, color);
            }
        }
    }

    bool can_go(int delta) const
    {
        Tab const* const tab = active_tab();
        if (!tab)
            return false;
        auto const target = static_cast<std::ptrdiff_t>(tab->index) + delta;
        return target >= 0 && target < static_cast<std::ptrdiff_t>(tab->history.size());
    }

    // Whether what the shell has to say is worth a box over the page: where
    // a link leads, what is loading, a notice — not that a load is done,
    // which is what a page being there already says.
    static bool status_worth_showing(std::string const& said) { return !said.empty() && !said.starts_with("Done"); }

    std::string status_text() const
    {
        if (hover_link)
            return hover_link->serialize();
        Tab const* const tab = active_tab();
        return tab ? tab->status : std::string();
    }

    // The page as text: runs on one line concatenate (words and the spaces
    // between them are separate runs), a new baseline starts a new line.
    static void collect_text(layout::Fragment const& fragment, std::string& out,
        float& last_baseline)
    {
        for (layout::TextRun const& run : fragment.runs) {
            if (!out.empty() && run.baseline_y != last_baseline)
                out += '\n';
            last_baseline = run.baseline_y;
            out += to_utf8(run.text);
        }
        for (layout::Fragment const& child : fragment.children)
            collect_text(child, out, last_baseline);
    }
};

// --- The public surface --------------------------------------------------------

Browser::Browser(Loader& loader, Theme theme, int width, int height)
    : m_impl(std::make_unique<Impl>(loader, std::move(theme), width, height))
{
}

// What an engine's shell is made with: the loader and the theme of the shell
// it is a tab of, the page's part of the window and the display's scale, the
// engine, and the tab — with the history it came with — it is the page of.
struct Browser::PageOnly {
    Loader& loader;
    Theme const& theme;
    Rect rect;
    float scale;
    Impl::Engine& engine;
    Impl::Tab& tab; // taken
    bool blank;
};

Browser::Browser(PageOnly const& page)
    : m_impl(std::make_unique<Impl>(page.loader, page.theme, page.rect.width, page.rect.height, page.engine, page.scale,
          std::move(page.tab), page.blank))
{
}

Browser::~Browser() = default;

std::unique_ptr<Browser> Browser::Impl::make_page(EngineSetup& setup, Engine& engine)
{
    return std::unique_ptr<Browser>(
        new Browser(PageOnly { *setup.loader, setup.theme, setup.rect, setup.scale, engine, setup.tab, setup.blank }));
}

std::shared_ptr<Browser::Impl::Engine> Browser::Impl::make_engine(Tab const& tab, Rect const& rect)
{
    auto engine = std::make_shared<Engine>();
    engine->shell = this;
    // The tab as the page's shell holds it: the container, and the history
    // the tab came with. A tab that is the one blank entry every new tab
    // begins as is drawn by the engine as it is made.
    Tab first;
    first.container = tab.container;
    first.history = tab.history;
    first.index = tab.index;
    first.scroll_y = tab.scroll_y;
    first.favicon = tab.favicon;
    first.favicon_key = tab.favicon_key;
    first.opener_link = tab.opener_link;
    first.opened_links = tab.opened_links;
    bool const blank = tab.history.size() == 1 && is_about_blank(tab.history.front().url) && !tab.history.front().unloaded
        && tab.history.front().bytes.empty();
    engine->began_blank = blank;
    engine->shown_told = &tab == active_tab();
    engine->bookmarks_told = bookmarks.changes();
    if (page_threads) {
        // The page's shell is made on the thread that is its own.
        std::shared_ptr<EngineSetup> const setup = std::make_shared<EngineSetup>();
        setup->loader = &loader;
        setup->theme = base_theme;
        setup->rect = rect;
        setup->scale = scale;
        setup->tab = std::move(first);
        setup->blank = blank;
        setup->shown = engine->shown_told;
        setup->downloads_directory = downloads_directory;
        setup->user_themes_directory = user_themes_directory;
        setup->theme_gallery_api = theme_gallery_api;
        setup->js_heap_limit = js_heap_limit;
        setup->newer_version = newer_version;
        setup->update_checks = update_checks;
        setup->update_waits = update_waits;
        setup->update_installs = update_installs;
        setup->notification_sites = notification_sites;
        setup->notifications_available = notifications_available;
        setup->worker_threads = worker_threads;
        setup->video_layers = video_layers;
        setup->in_layers = layered;
        setup->video_opener = video_opener;
        setup->containers = containers;
        setup->theme_presets = theme_presets;
        setup->bookmark_backups_directory = bookmark_backups_directory;
        setup->bookmark_sources_home = bookmark_sources_home;
        setup->clock = clock;
        setup->wall_clock = wall_clock;
        setup->window_active = window_active;
        setup->window_visible = window_visible;
        setup->caret_blinks = caret_blinks;
        setup->caret_blink_fixed = caret_blink_fixed;
        setup->spell = spell;
        setup->devtools_open = devtools_open;
        setup->find_open = find_open;
        setup->find_query = find_query;
        setup->bookmarks = bookmarks;
        engine->threaded = true;
        engine->told_rect = rect;
        engine->told_scale = scale;
        engine->wake_shell = wake_window;
        {
            std::lock_guard<std::mutex> const lock(page_wakes->mutex);
            page_wakes->engines.push_back(engine);
        }
        engine->thread.emplace([engine, setup] { run_engine(engine, setup); });
        return engine;
    }
    engine->browser.reset(new Browser(PageOnly { loader, base_theme, rect, scale, *engine, first, blank }));
    // What the shell was told and its pages keep a copy of.
    Impl& page = engine->page();
    page.page_shown = engine->shown_told;
    page.downloads_directory = downloads_directory;
    page.user_themes_directory = user_themes_directory;
    page.theme_gallery_api = theme_gallery_api;
    page.js_heap_limit = js_heap_limit;
    page.newer_version = newer_version;
    page.update_checks = update_checks;
    page.update_waits = update_waits;
    page.update_installs = update_installs;
    page.notification_sites = notification_sites;
    page.notifications_available = notifications_available;
    page.worker_threads = worker_threads;
    page.video_layers = video_layers;
    page.video_opener = video_opener;
    page.containers = containers;
    page.theme_presets = theme_presets;
    page.bookmark_backups_directory = bookmark_backups_directory;
    page.bookmark_sources_home = bookmark_sources_home;
    page.clock = clock;
    page.wall_clock = wall_clock;
    page.window_active = window_active;
    page.window_visible = window_visible;
    page.caret_blinks = caret_blinks;
    page.caret_blink_fixed = caret_blink_fixed;
    page.spell = spell;
    page.devtools_open = devtools_open;
    page.find_open = find_open;
    page.find_query = find_query;
    page.bookmarks = bookmarks;
    page.bookmarks_known = page.bookmarks.changes();
    return engine;
}

void Browser::set_pages_in_engines(bool apart)
{
    if (m_impl->pages_in_engines == apart || m_impl->engine_self)
        return;
    // The tabs there are start again, empty: before anything is opened
    // that is the one blank tab a shell begins with.
    std::vector<std::string> containers;
    for (Impl::Tab& tab : m_impl->tabs) {
        containers.push_back(tab.container);
        m_impl->retire(tab);
    }
    m_impl->tabs.clear();
    m_impl->pending.clear();
    m_impl->pending_windows.clear();
    m_impl->pending_closes.clear();
    // Nothing had been opened: what was counted was the blank tab's that
    // is gone, and the tab that takes its place is counted afresh.
    m_impl->profile = Profile {};
    m_impl->retired_profile = Profile {};
    m_impl->pages_in_engines = apart;
    m_impl->active = 0;
    for (std::string& container : containers)
        m_impl->add_blank_tab(std::move(container));
    m_impl->active = 0;
    m_impl->dirty.mark();
}

bool Browser::pages_in_engines() const { return m_impl->pages_in_engines; }

void Browser::set_page_threads(std::function<void()> wake)
{
    m_impl->page_threads = true;
    m_impl->wake_window = std::move(wake);
}

void Browser::set_video_layers(bool apart) { m_impl->video_layers = apart; }

void Browser::set_video_opener(std::function<std::shared_ptr<media::VideoPipeline>(std::string const& codec_id, std::span<std::uint8_t const> codec_private, std::string& error)> opener)
{
    m_impl->video_opener = std::move(opener);
}

bool Browser::page_threads() const { return m_impl->page_threads; }

std::function<void()> Browser::page_waker() const
{
    return [wakes = m_impl->page_wakes] {
        std::vector<std::shared_ptr<Impl::Engine>> engines;
        {
            std::lock_guard<std::mutex> const lock(wakes->mutex);
            for (std::weak_ptr<Impl::Engine> const& listed : wakes->engines) {
                if (std::shared_ptr<Impl::Engine> engine = listed.lock())
                    engines.push_back(std::move(engine));
            }
        }
        for (std::shared_ptr<Impl::Engine> const& engine : engines) {
            {
                std::lock_guard<std::mutex> const lock(engine->mutex);
                engine->poked = true;
            }
            engine->wake.notify_one();
        }
    };
}

void Browser::set_theme(Theme theme) { m_impl->set_base_theme(std::move(theme)); }

void Browser::open_palette(std::string const& query) { m_impl->open_palette(query); }
bool Browser::menu_open() const
{
    Impl::FrontPage const page = m_impl->front_page();
    return !m_impl->menus.empty() || (page && page->menu_open());
}

std::string Browser::menu_text() const
{
    // The shell's own menu, else the one the page in front has open.
    if (Impl::FrontPage const page = m_impl->front_page(); page && m_impl->menus.empty())
        return page->menu_text();
    return m_impl->menu_text();
}

bool Browser::choose_menu_item(std::string const& label)
{
    if (m_impl->front_page() && m_impl->menus.empty()) {
        bool chosen = false;
        m_impl->call_front([&chosen, &label](Browser& page) { chosen = page.choose_menu_item(label); });
        return chosen;
    }
    return m_impl->choose_menu_item(label);
}
void Browser::open_main_menu() { m_impl->open_main_menu(); }
bool Browser::palette_open() const { return m_impl->palette_open; }
std::string Browser::palette_selection() const { return m_impl->palette_selection(); }
void Browser::set_theme_presets(std::vector<ThemePreset> presets)
{
    m_impl->theme_presets = std::move(presets);
    m_impl->tell_pages([told = m_impl->theme_presets](Browser& page) { page.set_theme_presets(told); });
}
std::optional<std::string> Browser::take_theme_request()
{
    std::optional<std::string> request = std::move(m_impl->theme_request);
    m_impl->theme_request.reset();
    return request;
}

void Browser::set_hardware_video_decoding(bool on) { media::set_hardware_video_decoding(on); }
bool Browser::hardware_video_decoding() const { return media::hardware_video_decoding(); }
bool Browser::take_hardware_video_decoding_change()
{
    bool const changed = m_impl->hardware_video_changed;
    m_impl->hardware_video_changed = false;
    return changed;
}

bool Browser::take_privacy_control_change()
{
    bool const changed = m_impl->privacy_control_changed;
    m_impl->privacy_control_changed = false;
    return changed;
}

Theme const& Browser::theme() const { return m_impl->theme; }
std::vector<std::string> const& Browser::theme_problems() const { return m_impl->theme_problems; }

void Browser::set_scale(float scale)
{
    float const clamped = std::clamp(scale, 0.5f, 8.0f);
    if (!(scale > 0) || clamped == m_impl->scale)
        return;
    m_impl->close_menus(); // hung from a point of the old geometry
    m_impl->tell_pages([](Browser& page) { page.m_impl->close_menus(); });
    m_impl->scale = clamped;
    m_impl->theme = m_impl->base_theme.scaled(clamped);
    // Nothing is laid out here: see resize().
    m_impl->dirty.mark();
}

float Browser::scale() const { return m_impl->scale; }

void Browser::set_downloads_directory(std::string directory)
{
    m_impl->downloads_directory = std::move(directory);
    m_impl->tell_pages([told = m_impl->downloads_directory](Browser& page) { page.set_downloads_directory(told); });
}

void Browser::set_js_heap_limit(std::size_t bytes)
{
    m_impl->js_heap_limit = bytes;
    m_impl->tell_pages([bytes](Browser& page) { page.set_js_heap_limit(bytes); });
}

void Browser::set_update_notice(std::string newer_version, bool checks, bool waits, bool installs)
{
    m_impl->newer_version = newer_version;
    m_impl->update_checks = checks;
    m_impl->update_waits = waits && !newer_version.empty();
    m_impl->update_installs = installs;
    m_impl->tell_pages([newer_version, checks, waits, installs](Browser& page) { page.set_update_notice(newer_version, checks, waits, installs); });
}

void Browser::set_file_chooser(FileChooserFactory factory)
{
    m_impl->file_chooser = std::move(factory);
}

bool Browser::file_chooser_open() const
{
    return m_impl->open_chooser.has_value();
}

std::optional<std::string> Browser::builtin_chooser_shows() const
{
    if (!m_impl->builtin_chooser)
        return std::nullopt;
    return m_impl->builtin_chooser->folder() + " | " + m_impl->builtin_chooser->rows_text();
}

bool Browser::builtin_chooser_reading() const
{
    return m_impl->builtin_chooser && m_impl->builtin_chooser->reading();
}

void Browser::set_security_key_transport(std::shared_ptr<auth::Transport> transport, std::function<void()> wake)
{
    m_impl->key_settings.set_transport(transport, wake);
    m_impl->security_keys->set_transport(std::move(transport));
    m_impl->security_keys->set_wake(std::move(wake));
}

std::string Browser::key_sheet_shows() { return m_impl->front_key_sheet() ? m_impl->key_sheet.shows() : std::string(); }

std::string Browser::key_sheet_focus() { return m_impl->front_key_sheet() ? m_impl->key_sheet.focus_name() : std::string("none"); }

std::optional<Rect> Browser::key_sheet_button(std::string_view name)
{
    return m_impl->front_key_sheet() ? m_impl->key_sheet.button(name) : std::nullopt;
}

std::optional<Rect> Browser::key_sheet_account(std::size_t index)
{
    return m_impl->front_key_sheet() ? m_impl->key_sheet.account_row(index) : std::nullopt;
}

bool Browser::tab_has_key_request(std::size_t index) const
{
    return index < m_impl->tabs.size() && m_impl->security_keys->has_request(Impl::key_owner(m_impl->tabs[index]));
}

std::size_t Browser::security_key_requests() const { return m_impl->security_keys->active(); }

std::string Browser::key_settings_shows() { return m_impl->key_settings_up() ? m_impl->key_settings.shows() : std::string(); }

std::string Browser::key_settings_focus() { return m_impl->key_settings_up() ? m_impl->key_settings.focus_name() : std::string("none"); }

std::optional<Rect> Browser::key_settings_box(std::string_view name, std::optional<std::size_t> row)
{
    if (!m_impl->key_settings_up())
        return std::nullopt;
    return row ? m_impl->key_settings.row(*row) : m_impl->key_settings.button(name);
}

void Browser::set_builtin_chooser_folder(std::string folder)
{
    m_impl->builtin_chooser_folder = std::move(folder);
}

bool Browser::notices_coming() const
{
    return !m_impl->waiting_notices.empty();
}

void Browser::set_on_raise_window(std::function<void(std::string const& token)> raise)
{
    m_impl->raise_window = std::move(raise);
}

void Browser::set_notifier(platform::Notifier* notifier)
{
    m_impl->notifier = notifier;
    m_impl->hear_notifier();
}

void Browser::set_notification_sites(std::map<std::string, bool> sites)
{
    m_impl->notification_sites = std::move(sites);
    m_impl->tell_notification_sites();
}

std::map<std::string, bool> const& Browser::notification_sites() const
{
    return m_impl->notification_sites;
}

void Browser::set_on_notification_sites_changed(std::function<void()> changed)
{
    m_impl->on_notification_sites_changed = std::move(changed);
}

std::string Browser::editor_misspellings()
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->editor_misspellings();
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab)
        return {};
    m_impl->refresh_editor_spelling(*tab);
    std::string words;
    for (Impl::Tab::EditorMisspelling const& wrong : tab->editor_misspelled)
        words += (words.empty() ? "" : " ") + Impl::utf8_of(wrong.word);
    return words;
}

std::string Browser::question_focus() const
{
    std::optional<int> const at = m_impl->question_focus;
    return !at ? "none" : *at == 0 ? "allow" : *at == 1 ? "block" : "close";
}

std::string Browser::notification_question() const
{
    Impl::Tab const* const tab = m_impl->active_tab();
    std::string const* const site = tab ? m_impl->notification_question(*tab) : nullptr;
    return site ? Impl::site_shown(*site) : std::string();
}

void Browser::answer_notification_question(std::optional<bool> allowed)
{
    m_impl->answer_notification_question(m_impl->active, allowed);
}

void Browser::set_worker_threads(bindings::WorkerThreads* threads)
{
    m_impl->worker_threads = threads;
    m_impl->tell_pages([threads](Browser& page) { page.set_worker_threads(threads); });
}

void Browser::set_user_themes_directory(std::string directory)
{
    m_impl->user_themes_directory = std::move(directory);
    m_impl->tell_pages([told = m_impl->user_themes_directory](Browser& page) { page.set_user_themes_directory(told); });
}

void Browser::set_theme_gallery_source(std::string address)
{
    m_impl->theme_gallery_api = std::move(address);
    m_impl->tell_pages([told = m_impl->theme_gallery_api](Browser& page) { page.set_theme_gallery_source(told); });
}

void Browser::resize(int width, int height)
{
    // The size is taken, and that is all: no tab is laid out and no frame is
    // made. A window being dragged goes through dozens of sizes a second,
    // and a page laid out for each — every tab's, as this once did — is a
    // window that answers nothing for as long as the queue of sizes lasts.
    // The tab in front is laid out for the size there is when the next
    // frame is asked for (frame, ensure_fresh); the others when shown.
    if (std::max(width, 1) == m_impl->width && std::max(height, 1) == m_impl->height)
        return;
    m_impl->close_menus(); // hung from a point of the old geometry
    m_impl->ask_front([](Browser& shown) { shown.m_impl->close_menus(); });
    m_impl->width = std::max(width, 1);
    m_impl->height = std::max(height, 1);
    m_impl->dirty.mark();
}

int Browser::width() const { return m_impl->width; }
int Browser::height() const { return m_impl->height; }

void Browser::mouse_move(int x, int y) { m_impl->mouse_move(x, y); }
void Browser::drag_enter(int x, int y, std::vector<std::string> const& formats, DragReader read, DragAnswer answer)
{
    m_impl->os_drag_enter(x, y, formats, std::move(read), std::move(answer));
}
void Browser::set_drag_out(DragOutStarter start) { m_impl->drag_out_starter = std::move(start); }
void Browser::drag_out_ended(std::string const& effect) { m_impl->drag_out_ended(effect); }
void Browser::drag_move(int x, int y) { m_impl->os_drag_move(x, y); }
void Browser::drag_leave() { m_impl->os_drag_leave(); }
bool Browser::drag_drop(int x, int y) { return m_impl->os_drag_drop(x, y); }
void Browser::mouse_down(int x, int y, int button, platform::Modifiers modifiers)
{
    m_impl->caret_rests();
    m_impl->mouse_down(x, y, button, modifiers);
}
void Browser::mouse_up(int, int, int button) { m_impl->mouse_up(button); }

void Browser::wheel(int x, int y, int notches)
{
    if (m_impl->builtin_chooser) {
        m_impl->builtin_chooser->layout(m_impl->layout_chrome().content, m_impl->chooser_look());
        m_impl->builtin_chooser->wheel(x, y, notches);
        m_impl->dirty.mark();
        return;
    }
    m_impl->update_hover(x, y);
    if (!m_impl->menus.empty())
        return; // an open menu holds the pointer: nothing under it moves
    if (m_impl->pages_in_engines) {
        if (m_impl->page_rect().contains(x, y)) {
            auto const [px, py] = m_impl->to_page(x, y);
            std::uint64_t const step = m_impl->note_wheel(m_impl->may_scroll_ahead(px, py) ? -notches * m_impl->theme.scroll_step : 0);
            m_impl->ask_front([px, py, notches, step](Browser& page) {
                page.wheel(px, py, notches);
                page.m_impl->wheels_applied = step;
            });
        }
        return;
    }
    if (m_impl->layout_chrome().content.contains(x, y))
        m_impl->wheel_at(x, y, notches);
    m_impl->refresh_hover();
}

void Browser::scroll_pixels(int x, int y, int dx, int dy)
{
    static_cast<void>(dx); // the page scrolls vertically only, as the wheel does
    m_impl->update_hover(x, y);
    if (!m_impl->menus.empty())
        return;
    if (m_impl->pages_in_engines) {
        if (m_impl->page_rect().contains(x, y)) {
            auto const [px, py] = m_impl->to_page(x, y);
            std::uint64_t const step = m_impl->note_wheel(m_impl->may_scroll_ahead(px, py) ? dy : 0);
            m_impl->ask_front([px, py, dx, dy, step](Browser& page) {
                page.scroll_pixels(px, py, dx, dy);
                page.m_impl->wheels_applied = step;
            });
        }
        return;
    }
    if (m_impl->layout_chrome().content.contains(x, y))
        if (m_impl->wheel_to_page(x, y, dx, dy))
            m_impl->scroll_pixels_at(x, y, dy);
    m_impl->refresh_hover();
}

void Browser::key_down(platform::KeyEvent const& key)
{
    m_impl->caret_rests();
    m_impl->key_down(key);
}
void Browser::text_input(char32_t code_point)
{
    m_impl->caret_rests();
    m_impl->text_input(code_point);
}
void Browser::preedit(std::string const& text)
{
    m_impl->caret_rests();
    m_impl->set_preedit(text);
}
void Browser::commit_text(std::string const& text)
{
    m_impl->caret_rests();
    m_impl->commit_text(text);
}
std::optional<Rect> Browser::text_input_area() const { return m_impl->text_input_area(); }

void Browser::set_window_controls(bool shown)
{
    if (m_impl->window_controls == shown)
        return;
    m_impl->window_controls = shown;
    m_impl->refresh_hover();
    m_impl->dirty.mark();
}

bool Browser::window_controls() const { return m_impl->window_controls; }

Browser::WindowRequest Browser::take_window_request()
{
    WindowRequest const request = m_impl->window_request;
    m_impl->window_request = WindowRequest::None;
    return request;
}

void Browser::set_spell_service(std::shared_ptr<SpellService> spell)
{
    m_impl->spell = spell;
    m_impl->spell_seen = 0;
    m_impl->tell_pages([spell](Browser& page) { page.set_spell_service(spell); });
    m_impl->dirty.mark();
}

void Browser::set_caret_blinks(bool blinks, std::optional<platform::CaretBlink> fixed)
{
    m_impl->caret_blinks = blinks;
    m_impl->caret_blink_fixed = fixed;
    m_impl->tell_pages([blinks, fixed](Browser& page) { page.set_caret_blinks(blinks, fixed); });
    m_impl->dirty.mark();
}

void Browser::set_window_active(bool active)
{
    if (m_impl->window_active == active)
        return;
    m_impl->window_active = active;
    m_impl->tell_pages([active](Browser& page) { page.set_window_active(active); });
    m_impl->dirty.mark();
}

bool Browser::window_active() const { return m_impl->window_active; }

void Browser::set_window_visible(bool visible)
{
    if (m_impl->window_visible == visible)
        return;
    m_impl->window_visible = visible;
    m_impl->tell_pages([visible](Browser& page) { page.set_window_visible(visible); });
    if (!visible)
        return;
    // Shown again: a picture that moves goes on from the frame it stopped
    // on, its clock started afresh at the next paint — it does not play
    // back the time it was out of sight — and the whole frame is painted.
    for (Impl::ThemeLayers* const surface :
        { &m_impl->frame_pictures, &m_impl->toolbar_pictures, &m_impl->tab_background_pictures }) {
        for (Impl::ThemeLayers::Layer& layer : surface->layers)
            layer.next_frame_at = -1;
    }
    m_impl->dirty.mark();
}

bool Browser::window_visible() const { return m_impl->window_visible; }

std::string Browser::bookmarks_json() const { return m_impl->bookmarks.to_json(); }
std::uint64_t Browser::bookmarks_changes() const { return m_impl->bookmarks.changes(); }

bool Browser::restore_bookmarks(std::string_view json)
{
    std::optional<Bookmarks> read = Bookmarks::from_json(json);
    if (!read)
        return false;
    m_impl->bookmarks = std::move(*read);
    m_impl->refresh_hover();
    m_impl->dirty.mark();
    return true;
}

void Browser::bookmark_page() { m_impl->bookmark_page(); }

std::size_t Browser::import_bookmarks_html(std::string_view html)
{
    std::size_t const came = m_impl->bookmarks.import_netscape_html(html);
    m_impl->refresh_hover();
    m_impl->dirty.mark();
    return came;
}

void Browser::set_bookmark_backups_directory(std::string directory)
{
    m_impl->bookmark_backups_directory = std::move(directory);
    m_impl->tell_pages([told = m_impl->bookmark_backups_directory](Browser& page) { page.set_bookmark_backups_directory(told); });
}

void Browser::set_bookmark_sources_home(std::string home)
{
    m_impl->bookmark_sources_home = std::move(home);
    m_impl->tell_pages([told = m_impl->bookmark_sources_home](Browser& page) { page.set_bookmark_sources_home(told); });
}

std::vector<std::string> Browser::bookmarks_bar_titles() const
{
    ChromeLayout const c = m_impl->layout_chrome();
    std::vector<std::string> titles;
    for (std::uint64_t const id : c.bookmark_ids) {
        if (BookmarkNode const* const node = m_impl->bookmarks.find(id))
            titles.push_back(node->folder ? "[" + Impl::bookmark_label(*node) + "]" : Impl::bookmark_label(*node));
    }
    if (!c.bookmarks_overflow.is_empty())
        titles.push_back("\xc2\xbb");
    return titles;
}


void Browser::navigate(std::string const& typed) { m_impl->navigate(typed); }
void Browser::open(net::Url const& url) { m_impl->open(url); }
void Browser::open_in_new_tab(net::Url const& url) { m_impl->open_in_new_tab(url); }
void Browser::back() { m_impl->go(-1); }
void Browser::forward() { m_impl->go(+1); }
void Browser::reload() { m_impl->reload(); }
void Browser::new_tab() { m_impl->new_tab(); }
void Browser::close_tab(std::size_t index) { m_impl->close_tab(index); }
void Browser::select_tab(std::size_t index) { m_impl->select_tab(index); }
void Browser::reopen_closed_tab() { m_impl->reopen_closed_tab(); }
void Browser::duplicate_tab(std::size_t index) { m_impl->duplicate_tab(index); }

bool Browser::has_pending_load() const
{
    if (m_impl->page_threads) {
        // As the pages last said.
        return m_impl->page_requests_waiting()
            || std::any_of(m_impl->tabs.begin(), m_impl->tabs.end(), [](Impl::Tab const& tab) { return tab.page_loading; });
    }
    if (m_impl->pages_in_engines) {
        // A page of any tab's with a load under way, or something a page
        // has asked of the shell.
        return m_impl->page_requests_waiting()
            || std::any_of(m_impl->tabs.begin(), m_impl->tabs.end(),
                [](Impl::Tab const& tab) { return tab.engine && tab.engine->browser->has_pending_load(); });
    }
    if (load_ready() || m_impl->any_navigating())
        return true;
    // Pictures or fonts on their way to the page in front: nothing to do
    // now, and not done either.
    Impl::Tab const* const tab = m_impl->shown_tab();
    return tab && (tab->images_owed || tab->fonts_owed);
}

bool Browser::navigating() const
{
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab && (tab->navigating.has_value() || std::any_of(m_impl->pending.begin(), m_impl->pending.end(), [this](Impl::Pending const& load) {
        return load.tab == m_impl->active;
    }));
}

bool Browser::load_ready() const
{
    // (With the pages on threads of their own, their loading is theirs: the
    // shell's step is what a page has asked of it.)
    if (m_impl->page_threads)
        return m_impl->page_requests_waiting();
    if (m_impl->pages_in_engines) {
        return m_impl->page_requests_waiting()
            || std::any_of(m_impl->tabs.begin(), m_impl->tabs.end(),
                [](Impl::Tab const& tab) { return tab.engine && tab.engine->browser->load_ready(); });
    }
    if (!m_impl->pending.empty() || !m_impl->pending_windows.empty() || !m_impl->pending_closes.empty() || m_impl->any_navigation_ready())
        return true;
    Impl::Tab const* const tab = m_impl->shown_tab();
    return tab && (Impl::pictures_ready(*tab) || Impl::fonts_ready(*tab));
}

bool Browser::tick()
{
    // What the desktop says of the notices first: a page that hears of one
    // may have something to do about it in this same step.
    m_impl->hear_spell();
    bool const clipboard_heard = m_impl->hear_clipboard();
    bool const keys_heard = m_impl->hear_security_keys();
    bool const chooser_heard = m_impl->hear_chooser() || clipboard_heard || keys_heard;
    bool const notices_heard = m_impl->hear_notifier() || chooser_heard;
    if (m_impl->page_threads) {
        m_impl->hear_pages();
        m_impl->tell_shown();
        return m_impl->do_page_request() || notices_heard;
    }
    if (m_impl->pages_in_engines) {
        // What a page asked of the shell first, as a window a page asks for
        // always came first; then a step of the first page that has one to
        // take; and with none, a moment's wait by a page that is waiting.
        m_impl->tell_shown();
        if (m_impl->do_page_request())
            return true;
        for (int waiting = 0; waiting < 2; ++waiting) {
            for (std::size_t i = 0; i < m_impl->tabs.size(); ++i) {
                Impl::Tab& tab = m_impl->tabs[i];
                if (!tab.engine || !(waiting ? tab.engine->browser->has_pending_load() : tab.engine->browser->load_ready()))
                    continue;
                bool more = false;
                m_impl->ask(tab, [&more](Browser& page) { more = page.tick(); });
                return more || has_pending_load();
            }
        }
        return false;
    }
    // A window a page asked for opens first: its tab, then its load queued
    // like any other.
    if (!m_impl->pending_windows.empty()) {
        Impl::PendingWindow const window = m_impl->pending_windows.front();
        m_impl->pending_windows.erase(m_impl->pending_windows.begin());
        // (Asked of the shell it is a tab of, in an engine.)
        // Beside the tab whose page asked — in front, when a page asked.
        m_impl->open_tab_beside(window.container, window.url, window.opener, window.to_front, window.link);
    }
    // A window a script opened closes itself.
    if (!m_impl->pending_closes.empty()) {
        dom::Document const* const document = m_impl->pending_closes.front();
        m_impl->pending_closes.erase(m_impl->pending_closes.begin());
        if (Impl::Tab* const tab = m_impl->tab_of(document))
            m_impl->close_tab(m_impl->index_of(*tab));
        return true;
    }
    // A load begun on another thread is taken up where it has something to
    // show for itself.
    if (m_impl->advance_navigations())
        return true;
    if (m_impl->pending.empty()) {
        // The page shown takes the fonts that have come, and is laid out
        // in them.
        if (Impl::Tab* const tab = m_impl->shown_tab(); tab && tab->fonts_owed && Impl::fonts_ready(*tab)) {
            m_impl->continue_fonts(*tab);
            return true;
        }
        // The page shown takes the next of its pictures: those that have come.
        if (Impl::Tab* const tab = m_impl->shown_tab(); tab && tab->images_owed) {
            if (Impl::pictures_ready(*tab)) {
                m_impl->continue_images(*tab);
                return true;
            }
            // All still on their way: a moment's wait, as for a document —
            // on one of them, or, when none is followed here, on the clock.
            bool waited = false;
            for (std::shared_ptr<net::FetchTicket> const& ticket : tab->pictures_coming) {
                if (!ticket->done()) {
                    ticket->wait_for(5);
                    waited = true;
                    break;
                }
            }
            if (!waited)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return true;
        }
        // Fonts still on their way, and nothing else to do: a moment on one
        // of them, the same way.
        if (Impl::Tab* const tab = m_impl->shown_tab(); tab && tab->fonts_owed) {
            bool waited = false;
            for (std::shared_ptr<net::FetchTicket> const& ticket : tab->fonts_coming) {
                if (!ticket->done()) {
                    ticket->wait_for(5);
                    waited = true;
                    break;
                }
            }
            if (!waited)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return true;
        }
        // Nothing to do but wait for a fetch that is on its way: a moment of
        // that, so that a caller who ticks until the loading is over does
        // not spin — the window's own loop asks load_ready() and sleeps on
        // its events instead.
        for (Impl::Tab const& tab : m_impl->tabs) {
            if (!tab.navigating)
                continue;
            if (!tab.navigating->entry && tab.navigating->document)
                tab.navigating->document->wait_for(5);
            else if (!tab.navigating->blocking.empty() && tab.navigating->blocking.front())
                tab.navigating->blocking.front()->wait_for(5);
            return true;
        }
        return false;
    }
    Impl::Pending const load = m_impl->pending.front();
    m_impl->pending.erase(m_impl->pending.begin());
    return m_impl->perform(load);
}

std::string Browser::session_json() const { return m_impl->session_json(); }
bool Browser::restore_session(std::string_view json) { return m_impl->restore_session(json); }

void Browser::set_containers(std::vector<Container> containers)
{
    m_impl->containers = std::move(containers);
    m_impl->tell_pages([told = m_impl->containers](Browser& page) { page.set_containers(told); });
    m_impl->dirty.mark();
}
std::vector<Browser::Container> const& Browser::containers() const { return m_impl->containers; }
void Browser::new_tab_in(std::string const& container) { m_impl->new_tab_in(container); }
std::string const& Browser::active_container() const
{
    static std::string const none;
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? tab->container : none;
}

std::string Browser::storage_json() const { return m_impl->storage_json(); }
bool Browser::restore_storage(std::string_view json) { return m_impl->restore_storage(json); }
std::uint64_t Browser::storage_changes() const { return m_impl->storage_changes(); }
void Browser::set_storage_directory(std::string directory) { m_impl->storage_directory = std::move(directory); }
void Browser::forget_indexed_db() { m_impl->indexed_db.clear(); }

bool Browser::run_scripts()
{
    Impl& impl = *m_impl;
    bool ran = false;
    // The window's loop comes here every turn, and the notifier woke it:
    // what the desktop said of the notices is heard now, and the chooser.
    impl.hear_notifier();
    impl.hear_chooser();
    impl.hear_clipboard();
    impl.hear_security_keys();
    if (impl.page_threads) {
        // The pages' timers are their threads' to run: the shell hears what
        // the pages have said, and keeps its own clockwork.
        impl.hear_pages();
        impl.tell_shown();
        impl.tell_room();
        return impl.advance_clockwork();
    }
    if (impl.pages_in_engines) {
        // Every page's timers, each in its engine, in the tabs' order; then
        // the shell's own clockwork.
        impl.tell_shown();
        for (std::size_t i = 0; i < impl.tabs.size(); ++i) {
            if (impl.tabs[i].engine)
                impl.ask(impl.tabs[i], [&ran](Browser& page) { ran = page.run_scripts() || ran; });
        }
        if (impl.advance_clockwork())
            ran = true;
        return ran;
    }
    for (Impl::Tab& tab : impl.tabs) {
        if (!tab.realm)
            continue;
        impl.script_started = std::chrono::steady_clock::now();
        if (tab.realm->run_pending())
            ran = true;
    }
    // Full screen whose page is gone — navigated away, or its tab closed —
    // gives the window and the chrome back.
    if (impl.fullscreen_document != nullptr && impl.tab_of(impl.fullscreen_document) == nullptr) {
        impl.fullscreen_document = nullptr;
        impl.window_request = WindowRequest::ExitFullscreen;
        impl.dirty.mark();
    }
    Impl::Tab* const shown = impl.shown_tab();
    if (shown) {
        impl.take_video_frames(*shown);
        impl.update_media_controls(*shown);
        impl.ensure_fresh(*shown);
    }
    for (Impl::Tab& tab : impl.tabs) {
        if (&tab != shown)
            impl.keep_title(tab);
    }
    impl.serve_accessibility();
    // The shell's own clockwork rides the same wake: a theme's pictures
    // that move.
    if (impl.advance_clockwork())
        ran = true;
    return ran;
}

std::optional<double> Browser::next_timer_ms() const
{
    std::optional<double> soonest;
    if (m_impl->page_threads)
        return m_impl->next_clockwork_ms();
    if (m_impl->pages_in_engines) {
        // The soonest of the pages' timers, and of the theme's pictures.
        std::optional<double> due;
        for (Impl::Tab const& tab : m_impl->tabs) {
            if (!tab.engine)
                continue;
            if (std::optional<double> const its = tab.engine->browser->next_timer_ms(); its && (!due || *its < *due))
                due = its;
        }
        if (std::optional<double> const theme = m_impl->next_clockwork_ms(); theme && (!due || *theme < *due))
            due = theme;
        return due;
    }
    for (Impl::Tab const& tab : m_impl->tabs) {
        if (!tab.realm)
            continue;
        if (std::optional<double> const due = tab.realm->next_timer_due()) {
            if (!soonest || *due < *soonest)
                soonest = *due;
        }
    }
    std::optional<double> due;
    if (soonest)
        due = std::max(0.0, *soonest - m_impl->script_now());
    if (std::optional<double> const theme = m_impl->next_clockwork_ms()) {
        if (!due || *theme < *due)
            due = *theme;
    }
    return due;
}

void Browser::set_clock(std::function<double()> now)
{
    m_impl->clock = std::move(now);
    m_impl->tell_pages([told = m_impl->clock](Browser& page) { page.set_clock(told); });
}

void Browser::set_wall_clock(std::function<WallTime()> now)
{
    m_impl->wall_clock = std::move(now);
    m_impl->tell_pages([told = m_impl->wall_clock](Browser& page) { page.set_wall_clock(told); });
}
std::size_t Browser::blocked_requests() const { return m_impl->loader.blocked_requests(); }

std::string Browser::console_text() const
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->console_text();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab)
        return {};
    std::string text;
    for (std::string const& line : tab->console)
        text += line + "\n";
    return text;
}

Bitmap const& Browser::frame()
{
    // The frame is made at the window's size when one is asked for, and not
    // as the sizes come in (see resize); the tab in front is laid out for
    // that size here, once.
    if (m_impl->frame.width() != m_impl->width || m_impl->frame.height() != m_impl->height) {
        m_impl->frame = Bitmap(m_impl->width, m_impl->height, m_impl->theme.chrome_background);
        m_impl->dirty.mark();
        m_impl->note_frame_painted(std::nullopt);
    }
    if (m_impl->pages_in_engines)
        m_impl->take_picture(); // the page in front paints itself, in its engine
    if (Impl::Tab* const tab = m_impl->active_tab())
        m_impl->ensure_fresh(*tab);
    if (m_impl->dirty || m_impl->header_dirty || m_impl->content_dirty || m_impl->tall_pending)
        m_impl->paint();
    if (m_impl->video_dirty)
        m_impl->paint_videos();
    if (m_impl->layered && !m_impl->making_plan) {
        // The plan, put together as a compositor that keeps its pictures
        // would: what a window that draws layers shows.
        m_impl->make_plan();
        m_impl->plan_compositor.render(m_impl->plan, m_impl->plan_frame);
        return m_impl->plan_frame;
    }
    return m_impl->frame;
}

void Browser::set_layered(bool layered)
{
    if (m_impl->engine_self || m_impl->layered == layered)
        return;
    m_impl->layered = layered;
    m_impl->dirty.mark();
    m_impl->note_frame_painted(std::nullopt);
}

bool Browser::layered() const { return m_impl->layered; }

gpu::FramePlan const& Browser::frame_plan()
{
    m_impl->making_plan = true;
    static_cast<void>(frame());
    m_impl->making_plan = false;
    m_impl->make_plan();
    return m_impl->plan;
}

bool Browser::needs_paint() const
{
    if (m_impl->page_threads) {
        // A picture the page in front has published and the frame has not.
        Impl::Tab const* const tab = m_impl->active_tab();
        if (Impl::Engine* const engine = tab ? tab->engine.get() : nullptr) {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            if (engine != m_impl->picture_of || engine->pictures != engine->pictures_taken)
                return true;
        }
    } else if (Impl::FrontPage const page = m_impl->front_page(); page && page->needs_paint()) {
        return true;
    }
    return m_impl->dirty || m_impl->header_dirty || m_impl->video_dirty || m_impl->content_dirty || m_impl->tall_pending;
}

void Browser::settle_video(double timeout_ms)
{
    if (m_impl->front_page()) {
        m_impl->call_front([timeout_ms](Browser& page) { page.settle_video(timeout_ms); });
        return;
    }
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || !tab->realm)
        return;
    tab->realm->settle_video(timeout_ms);
    m_impl->take_video_frames(*tab);
    m_impl->update_media_controls(*tab);
}
Profile const& Browser::profile() const { return m_impl->whole_profile(); }

Browser::EngineAccount Browser::engine_account() const
{
    EngineAccount account;
    if (m_impl->page_threads) {
        Impl::Tab const* const front = m_impl->active_tab();
        return front ? front->page_account : account;
    }
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->engine_account();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->realm)
        return account;
    js::Interpreter& interpreter = tab->realm->interpreter();
    js::Interpreter::Account const& code = interpreter.account();
    js::Heap::Account const& heap = interpreter.heap().account();
    account.engine_ms = tab->realm->stats().script_ms;
    account.parse_ms = code.parse_ms;
    account.bodies_parsed_late = code.bodies_parsed_late;
    account.late_parse_ms = code.late_parse_ms;
    account.programs_parsed_ahead = code.programs_parsed_ahead;
    account.parse_ahead_ms = code.parse_ahead_ms;
    account.parse_ahead_wait_ms = code.parse_ahead_wait_ms;
    account.compile_ms = code.compile_ms;
    account.functions_compiled = code.functions_compiled;
    account.blocks_compiled_to_machine = code.blocks_compiled_to_machine;
    account.machine_compile_ms = code.machine_compile_ms;
    account.vm_ms = code.vm_ms;
    account.natives_ms = code.natives_ms;
    account.ic_hits = interpreter.cache_hits();
    account.ic_misses = interpreter.cache_misses();
    account.gc_ms = heap.collect_ms;
    account.gc_longest_ms = heap.longest_collect_ms;
    account.collections = heap.collections;
    account.live_cells = heap.live_cells;
    account.live_bytes = heap.live_bytes;
    return account;
}

std::size_t Browser::pictures() const
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->pictures();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab)
        return 0;
    std::size_t decoded = 0;
    for (auto const& [element, image] : tab->images) {
        if (image.bitmap)
            ++decoded;
    }
    return decoded;
}

platform::Cursor Browser::cursor() const
{
    // The band along the edges of a frame the shell draws resizes the
    // window: the pointer says so before it is pressed, as every desktop's
    // frame does, or nobody would find it.
    if (m_impl->window_controls && m_impl->mouse_x >= 0 && m_impl->mouse_y >= 0) {
        using Request = Browser::WindowRequest;
        switch (m_impl->resize_edge_at(m_impl->mouse_x, m_impl->mouse_y)) {
        case Request::ResizeTop:
        case Request::ResizeBottom: return Cursor::ResizeVertical;
        case Request::ResizeLeft:
        case Request::ResizeRight: return Cursor::ResizeHorizontal;
        case Request::ResizeTopLeft:
        case Request::ResizeBottomRight: return Cursor::ResizeDiagonalDown;
        case Request::ResizeTopRight:
        case Request::ResizeBottomLeft: return Cursor::ResizeDiagonalUp;
        default: break;
        }
    }
    if (m_impl->drag_op) {
        std::string const& operation = m_impl->drag_op->operation;
        return operation == "copy" ? Cursor::DragCopy : operation == "move" ? Cursor::DragMove : operation == "link" ? Cursor::DragLink : Cursor::NoDrop;
    }
    if (m_impl->hover == Impl::Hover::Content && m_impl->pages_in_engines) {
        // What the pointer is over on the page is the page's to say.
        if (m_impl->page_threads) {
            Impl::Tab const* const front = m_impl->active_tab();
            return front ? front->page_cursor : Cursor::Arrow;
        }
        if (Impl::FrontPage const page = m_impl->front_page())
            return page->cursor();
        return Cursor::Arrow;
    }
    if (m_impl->hover == Impl::Hover::Content) {
        // The page's own word first (CSS UI 4 `cursor`); `auto` is by what
        // is there, as in every engine: an I-beam in a text field and over
        // words that can be selected, a hand over a link, else the arrow.
        Impl::CursorAsk const ask = m_impl->cursor_ask_at(m_impl->mouse_x, m_impl->mouse_y);
        if (ask.keyword != css::Cursor::Auto)
            return Impl::shape_of(ask.keyword);
        if (dom::Element const* const control = m_impl->control_at(m_impl->mouse_x, m_impl->mouse_y))
            return layout::is_text_kind(layout::control_kind(*control)) ? Cursor::Text
                                                                          : Cursor::Arrow;
        if (m_impl->hover_link)
            return Cursor::Hand;
        if (ask.over_words)
            return Cursor::Text;
    }
    if (m_impl->hover == Impl::Hover::Address)
        return Cursor::Text;
    return Cursor::Arrow;
}

std::string Browser::window_title() const
{
    std::string const title = page_title();
    return title.empty() ? std::string("Sashfold") : title + " - Sashfold";
}

std::size_t Browser::tab_count() const { return m_impl->tabs.size(); }
std::size_t Browser::active_tab() const { return m_impl->active; }
std::string Browser::tab_title(std::size_t index) const
{
    return index < m_impl->tabs.size() ? m_impl->tab_title(m_impl->tabs[index]) : std::string();
}
std::size_t Browser::closed_tab_count() const { return m_impl->closed_tabs.size(); }
bool Browser::tab_pinned(std::size_t index) const { return index < m_impl->tabs.size() && m_impl->tabs[index].pinned; }

net::Url const* Browser::current_url() const
{
    HistoryEntry const* const entry = current_entry();
    return entry ? &entry->final_url : nullptr;
}

HistoryEntry const* Browser::current_entry() const
{
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? tab->current() : nullptr;
}

bool Browser::can_go_back() const { return m_impl->can_go(-1); }
bool Browser::can_go_forward() const { return m_impl->can_go(+1); }
std::string const& Browser::address_text() const { return m_impl->address; }
bool Browser::address_focused() const { return m_impl->address_focus; }

std::pair<std::size_t, std::size_t> Browser::address_selection() const
{
    if (m_impl->select_all)
        return { 0, m_impl->address.size() };
    std::size_t const caret = std::min(m_impl->caret, m_impl->address.size());
    return { caret, caret };
}

std::string Browser::chrome_focus_name() const
{
    using Stop = Impl::ChromeStop;
    if (m_impl->address_focus)
        return "address";
    if (!m_impl->chrome_focus)
        return "";
    switch (*m_impl->chrome_focus) {
    case Stop::Back: return "back";
    case Stop::Forward: return "forward";
    case Stop::Reload: return "reload";
    case Stop::Address: return "address";
    case Stop::Star: return "star";
    case Stop::Reader: return "reader";
    case Stop::Menu: return "menu";
    }
    return "";
}
std::string Browser::status_text() const
{
    // The words at the page's foot are the page's to say, where it is in
    // an engine: where a link leads, what is loading.
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->status_text();
    return m_impl->status_text();
}

std::string Browser::page_title() const
{
    HistoryEntry const* const entry = current_entry();
    return entry ? entry->title : std::string();
}

std::string Browser::page_html() const
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->page_html();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->document)
        return std::string();
    // With every shadow tree, each as the <template shadowrootmode> under
    // its host: most of a page built from components is inside them.
    html::ShadowRootSerialization shadow;
    dom::Node const& top = *tab->document;
    dom::for_each_shadow_including(top, [&shadow](dom::Node const& node) {
        if (node.is_shadow_root())
            shadow.roots.push_back(static_cast<dom::ShadowRoot const*>(&node));
    });
    return html::serialize_children(*tab->document, shadow);
}

namespace {

// The fragment tree as --dump-layout prints it: one box per line with its
// element, position, size and flags, then its text runs.
void write_fragments(std::ostream& out, layout::Fragment const& fragment, int depth)
{
    std::string const indent(static_cast<std::size_t>(depth) * 2, ' ');
    std::string name = "anonymous";
    if (fragment.element) {
        name = fragment.element->local_name();
        if (dom::Attr const* id = fragment.element->find_attribute("id"))
            name += "#" + id->value;
        if (dom::Attr const* class_attribute = fragment.element->find_attribute("class"))
            name += "." + class_attribute->value;
    }
    std::string flags;
    if (fragment.floating)
        flags += " float";
    if (fragment.positioned)
        flags += fragment.out_of_flow ? " out-of-flow" : " positioned";
    if (fragment.stacking_context)
        flags += " stacking-context";
    if (fragment.image)
        flags += " image";
    if (fragment.control)
        flags += " control";
    // What the box paints with: its colour, its opacity when below one, its
    // SVG fill when it is an image box — for an icon laid out and not seen.
    if (fragment.style != nullptr) {
        auto const hex = [](Color const& c) {
            char text[16];
            std::snprintf(text, sizeof text, "#%02x%02x%02x", c.r, c.g, c.b);
            return std::string(text) + (c.a == 255 ? std::string() : "/" + std::to_string(c.a));
        };
        flags += " color=" + hex(fragment.style->color);
        if (fragment.style->opacity < 1)
            flags += " opacity=" + std::to_string(fragment.style->opacity);
        if (fragment.style->hidden())
            flags += " hidden";
        if (fragment.image) {
            css::SvgPaint const& fill = fragment.style->fill;
            flags += std::string(" fill=")
                + (fill.kind == css::SvgPaint::Kind::None            ? std::string("none")
                      : fill.kind == css::SvgPaint::Kind::CurrentColor ? std::string("currentColor")
                      : fill.kind == css::SvgPaint::Kind::Reference    ? "url(#" + fill.reference + ")"
                                                                        : hex(fill.color));
        }
    }
    out << indent << name << " @ " << fragment.x << "," << fragment.y << " " << fragment.width << "x" << fragment.height << flags << "\n";
    for (layout::TextRun const& run : fragment.runs)
        out << indent << "  \"" << to_utf8(run.text) << "\" @ " << run.x << "," << run.baseline_y << " w " << run.width << "\n";
    for (layout::Fragment const& child : fragment.children)
        write_fragments(out, child, depth + 1);
}

}

std::string Browser::layout_text() const
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->layout_text();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->document)
        return {};
    std::ostringstream out;
    write_fragments(out, tab->layout.root, 0);
    return out.str();
}

std::string Browser::page_text() const
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->page_text();
    Impl::Tab const* const tab = m_impl->active_tab();
    std::string text;
    float last_baseline = 0;
    if (tab && tab->document) {
        Impl::collect_text(tab->layout.root, text, last_baseline);
        // The frames' documents' text after the page's, each frame's after
        // the one it is in.
        std::function<void(DrawnFrames const&)> const frames = [&](DrawnFrames const& drawn) {
            for (auto const& [element, frame] : drawn) {
                if (!frame.view)
                    continue;
                Impl::collect_text(frame.view->layout.root, text, last_baseline);
                frames(frame.view->frames);
            }
        };
        frames(tab->frames);
    }
    return text;
}

int Browser::scroll_y() const
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->scroll_y();
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? tab->scroll_y : 0;
}

std::pair<int, int> Browser::box_scroll_at(int x, int y) const
{
    if (Impl::FrontPage const page = m_impl->front_page()) {
        auto const [px, py] = m_impl->to_page(x, y);
        return page->box_scroll_at(px, py);
    }
    Impl::Tab* const tab = m_impl->active_tab();
    std::optional<std::pair<float, float>> const point = m_impl->page_point(x, y);
    if (!tab || !point)
        return { 0, 0 };
    // Inside a frame, the innermost scrolling thing under the point is a box
    // of the frame's document, else the document itself down its frame.
    std::vector<Impl::FrameStep> const chain = Impl::frames_at(*tab, point->first, point->second);
    if (!chain.empty()) {
        Impl::FrameStep const& step = chain.back();
        if (layout::Fragment const* const box = Impl::scrollport_at(step.view->layout.root, step.x, step.y)) {
            layout::ScrollOffset const at = layout::scroll_of(*box, &step.view->scrolls);
            return { static_cast<int>(at.x + 0.5f), static_cast<int>(at.y + 0.5f) };
        }
        return { 0, step.view->scroll_y };
    }
    layout::Fragment const* const box
        = Impl::scrollport_at(tab->layout.root, point->first, point->second);
    if (!box)
        return { 0, 0 };
    layout::ScrollOffset const at = layout::scroll_of(*box, &tab->scrolls);
    return { static_cast<int>(at.x + 0.5f), static_cast<int>(at.y + 0.5f) };
}

std::optional<net::Url> Browser::link_at(int x, int y) const
{
    if (Impl::FrontPage const page = m_impl->front_page()) {
        auto const [px, py] = m_impl->to_page(x, y);
        return page->link_at(px, py);
    }
    return m_impl->link_at(x, y);
}

std::optional<std::pair<int, int>> Browser::find_text(std::string const& text, std::size_t nth) const
{
    if (Impl::FrontPage const page = m_impl->front_page()) {
        // Found in the page's own frame, and given as a point of the window.
        std::optional<std::pair<int, int>> at = page->find_text(text, nth);
        if (at) {
            Rect const rect = m_impl->page_rect();
            at->first += rect.x;
            at->second += rect.y;
        }
        return at;
    }
    std::size_t skip = nth;
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || !tab->document || text.empty())
        return std::nullopt;
    ChromeLayout const chrome = m_impl->layout_chrome();
    std::optional<Impl::TextHit> const hit = m_impl->find_text_in(tab->layout.root, text, *tab, chrome, skip);
    if (hit)
        return std::make_pair(hit->x, hit->y);
    // Then the frames' documents, the found run's center moved by where its
    // frame's document sits on the page.
    std::function<std::optional<std::pair<int, int>>(DrawnFrames&)> const search
        = [&](DrawnFrames& drawn) -> std::optional<std::pair<int, int>> {
        for (auto& [element, frame] : drawn) {
            if (!frame.view)
                continue;
            if (std::optional<Impl::TextHit> const found = m_impl->find_text_in(frame.view->layout.root, text, *tab, chrome, skip)) {
                auto const [ox, oy] = Impl::origin_of(Impl::frames_to(*tab, element));
                return std::make_pair(found->x + static_cast<int>(std::lround(ox)), found->y + static_cast<int>(std::lround(oy)));
            }
            if (std::optional<std::pair<int, int>> const inner = search(frame.view->frames))
                return inner;
        }
        return std::nullopt;
    };
    return search(tab->frames);
}

ChromeLayout Browser::chrome_layout() const
{
    ChromeLayout chrome = m_impl->layout_chrome();
    if (Impl::FrontPage const page = m_impl->front_page()) {
        // The menus the page in front has open, and the panel under it, are
        // in its own frame: given here as they lie in the window.
        Rect const rect = m_impl->page_rect();
        ChromeLayout const its = page->chrome_layout();
        auto const placed = [&rect](Rect box) {
            if (!box.is_empty()) {
                box.x += rect.x;
                box.y += rect.y;
            }
            return box;
        };
        if (chrome.menus.empty()) {
            for (MenuBox const& menu : its.menus) {
                MenuBox moved;
                moved.box = placed(menu.box);
                for (Rect const& row : menu.rows)
                    moved.rows.push_back(placed(row));
                chrome.menus.push_back(std::move(moved));
            }
        }
        chrome.content = placed(its.content);
        chrome.status = placed(its.status);
        chrome.devtools = placed(its.devtools);
        chrome.devtools_tree = placed(its.devtools_tree);
        chrome.devtools_styles = placed(its.devtools_styles);
    }
    return chrome;
}

namespace {

// The first control with this name in the page's document, else in a
// frame's, each frame's document after the one it is in.
dom::Element const* control_named_anywhere(dom::Document const& document, DrawnFrames const& frames, std::string const& name)
{
    if (dom::Element const* const control = control_named(document, name))
        return control;
    for (auto const& [element, frame] : frames) {
        if (!frame.view)
            continue;
        if (dom::Element const* const control = control_named_anywhere(*frame.view->document, frame.view->frames, name))
            return control;
    }
    return nullptr;
}

}

bool Browser::focus_control(std::string const& name)
{
    if (m_impl->front_page()) {
        bool focused = false;
        m_impl->call_front([&focused, &name](Browser& page) { focused = page.focus_control(name); });
        return focused;
    }
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || !tab->document)
        return false;
    dom::Element const* const control = control_named_anywhere(*tab->document, tab->frames, name);
    if (!control || !layout::is_control(*control))
        return false;
    m_impl->focus_control(*tab, control, false);
    m_impl->caret_to_end(*tab, *control);
    m_impl->relayout(*tab);
    m_impl->dirty.mark();
    return true;
}

std::optional<std::string> Browser::control_value(std::string const& name) const
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->control_value(name);
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->document)
        return std::nullopt;
    dom::Element const* const control = control_named_anywhere(*tab->document, tab->frames, name);
    if (!control)
        return std::nullopt;
    return layout::control_value(*control, &tab->controls);
}

std::string Browser::focused_control_name() const
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return m_impl->address_focus || m_impl->find_focus ? std::string() : page->focused_control_name();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->controls.focused)
        return "";
    // A control by its name; an element that has none (an editing host)
    // by its id.
    dom::Attr const* name = tab->controls.focused->find_attribute("name");
    if (!name)
        name = tab->controls.focused->find_attribute("id");
    return name ? name->value : "";
}

dom::Element const* Browser::focused_element() const
{
    if (m_impl->address_focus || m_impl->find_focus || m_impl->chrome_focus)
        return nullptr;
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->controls.focused || !tab->controls.focused->is_connected())
        return nullptr;
    return tab->controls.focused;
}

bool Browser::focus_element(dom::Element const& element)
{
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || !tab->document || !Impl::tab_holds_node(*tab, &element))
        return false;
    dom::focus::Environment const env = m_impl->focus_environment(*tab);
    dom::Element const* target = &element;
    if (dom::ShadowRoot const* const shadow = element.shadow_root(); shadow && shadow->delegates_focus)
        target = dom::focus::focus_delegate(element, env);
    else if (!dom::focus::is_focusable_area(element, env))
        target = nullptr;
    if (!target)
        return false;
    m_impl->chrome_focus.reset();
    m_impl->blur_address();
    m_impl->focus_by_keyboard(*tab, *target);
    return true;
}

bool Browser::focus_element_with_id(std::string const& id)
{
    if (m_impl->front_page()) {
        bool focused = false;
        m_impl->call_front([&focused, &id](Browser& page) { focused = page.focus_element_with_id(id); });
        return focused;
    }
    Impl::Tab const* const tab = m_impl->active_tab();
    dom::Element const* const element = tab && tab->document ? element_by_id(*tab->document, id) : nullptr;
    return element && focus_element(*element);
}

std::string Browser::focused_element_id() const
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return m_impl->address_focus || m_impl->find_focus || m_impl->chrome_focus ? std::string() : page->focused_element_id();
    Impl::Tab const* const tab = m_impl->active_tab();
    if (!tab || !tab->controls.focused)
        return "";
    dom::Attr const* const id = tab->controls.focused->find_attribute("id");
    return id ? id->value : "";
}

std::string Browser::selected_text() const
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->selected_text();
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? Impl::selected_text(*tab) : std::string();
}

bool Browser::select_text(std::string const& text)
{
    if (m_impl->front_page()) {
        bool selected = false;
        m_impl->call_front([&selected, &text](Browser& page) { selected = page.select_text(text); });
        if (selected)
            m_impl->blur_address();
        return selected;
    }
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || text.empty())
        return false;
    std::u32string const needle = decode_utf8(text);
    // A line is a stretch of runs sharing a baseline, in tree order; the
    // text may span several of its runs. The page's runs first, then each
    // frame's.
    auto const find_in = [&](std::vector<layout::TextRun const*> const& runs) -> std::optional<Impl::Selection> {
        std::size_t line_start = 0;
        while (line_start < runs.size()) {
            std::size_t line_end = line_start + 1;
            while (line_end < runs.size() && runs[line_end]->baseline_y == runs[line_start]->baseline_y)
                ++line_end;
            std::u32string line;
            std::vector<std::size_t> starts; // each run's offset within `line`
            for (std::size_t i = line_start; i < line_end; ++i) {
                starts.push_back(line.size());
                line += runs[i]->text;
            }
            std::size_t const at = line.find(needle);
            if (at != std::u32string::npos) {
                auto const locate = [&](std::size_t index) {
                    std::size_t run = 0;
                    for (std::size_t k = 0; k < starts.size(); ++k) {
                        if (starts[k] <= index)
                            run = k;
                    }
                    return Impl::TextPosition { line_start + run, index - starts[run] };
                };
                return Impl::Selection { locate(at), locate(at + needle.size()) };
            }
            line_start = line_end;
        }
        return std::nullopt;
    };
    m_impl->clear_selection(*tab);
    if (std::optional<Impl::Selection> const found = find_in(tab->runs)) {
        tab->selection = *found;
        m_impl->blur_address();
        m_impl->dirty.mark();
        return true;
    }
    std::function<bool(DrawnFrames&)> const search = [&](DrawnFrames& drawn) {
        for (auto& [element, frame] : drawn) {
            if (!frame.view)
                continue;
            if (std::optional<Impl::Selection> const found = find_in(frame.view->runs)) {
                tab->selection = *found;
                tab->selection_frame = element;
                tab->selection_view = frame.view;
                m_impl->repaint_frames(*tab, Impl::frames_to(*tab, element));
                m_impl->blur_address();
                return true;
            }
            if (search(frame.view->frames))
                return true;
        }
        return false;
    };
    return search(tab->frames);
}

std::string Browser::find_status() const
{
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? m_impl->find_status(*tab) : std::string();
}

void Browser::toggle_reader() { m_impl->toggle_reader(); }

std::size_t Browser::hint_count() const
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->hint_count();
    return m_impl->hints_active ? m_impl->hints.size() : 0;
}

bool Browser::inspect_text(std::string const& text)
{
    if (m_impl->front_page()) {
        bool inspected = false;
        m_impl->call_front([&inspected, &text](Browser& page) { inspected = page.inspect_text(text); });
        return inspected;
    }
    Impl::Tab* const tab = m_impl->active_tab();
    if (!tab || text.empty())
        return false;
    std::u32string const needle = decode_utf8(text);
    for (layout::TextRun const* const run : tab->runs) {
        if (run->element && run->text.find(needle) != std::u32string::npos) {
            m_impl->inspect(*tab, run->element);
            return true;
        }
    }
    return false;
}

std::string Browser::inspected_summary() const
{
    if (Impl::FrontPage const page = m_impl->front_page())
        return page->inspected_summary();
    Impl::Tab const* const tab = m_impl->active_tab();
    return tab ? Impl::node_summary(tab->inspected) : std::string();
}

}
