#include "a11y/PageSources.h"
#include "a11y/Tree.h"
#include "auth/Transport.h"
#include "bindings/LayoutOracle.h"
#include "bindings/Realm.h"
#include "bindings/Workers.h"
#include "core/Ascii.h"
#include "core/TraceClock.h"
#include "core/Bitmap.h"
#include "core/Json.h"
#include "core/Png.h"
#include "core/Unicode.h"
#include "css/Parser.h"
#include "css/StyleResolver.h"
#include "css/Stylesheets.h"
#include "dom/Dom.h"
#include "ext/NativeHosts.h"
#include "html/DocumentBase.h"
#include "html/Serializer.h"
#include "html/TreeBuilder.h"
#include "xml/Parser.h"
#include "html/TreeDump.h"
#include "js/Runtime.h"
#include "layout/Layout.h"
#include "net/Http.h"
#include "net/Proxy.h"
#include "paint/Painter.h"
#include "platform/Print.h"
#include "platform/Appearance.h"
#include "platform/CaretBlink.h"
#include "platform/Clipboard.h"
#include "platform/Confine.h"
#include "platform/Fonts.h"
#include "platform/UserFolders.h"
#include "platform/Memory.h"
#include "platform/MemoryWatch.h"
#include "platform/Presence.h"
#include "platform/Notifier.h"
#include "platform/Tls.h"
#include "platform/Window.h"
#if defined(__linux__)
#include "platform/linux/Doorkeeper.h"
#include "platform/linux/SecretPlaces.h"
#include "platform/linux/FidoHidLinux.h"
#endif
#include "text/Face.h"
#include "text/FontManager.h"
#include "text/SashfoldMono.h"
#include "text/TrueType.h"
#include "ui/BookmarkSources.h"
#include "ui/Bookmarks.h"
#include "ui/Browser.h"
#include "ui/CaptureHub.h"
#include "ui/ChromeAccessibility.h"
#include "ui/PdfViewer.h"
#include "ui/SpellService.h"
#include "ui/Cosmetic.h"
#include "ui/Downloads.h"
#include "ui/Frames.h"
#include "ui/InternalPages.h"
#include "ui/PageImages.h"
#include "ui/Script.h"
#include "ui/UpdateCheck.h"
#include "ui/UpdatePackage.h"
#include "ui/ShellLoader.h"
#include "ui/Theme.h"
#include "ui/ThemeImport.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <condition_variable>
#include <map>
#include <set>
#include <mutex>
#include <thread>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace sashfold;

namespace {

int usage(char const* program)
{
    std::cerr << "usage: " << program << " [url] [--theme <file.json>] [--blocklists <dir>] [--downloads <dir>] [--profile <dir>] [--no-update-check]\n"
              << "                 [--proxy <address>|direct]   (every request through this proxy, or none, whatever the settings say)\n"
              << "                 [--exit-after ms] [--timings out.json] [--width N] [--height N]   (a headless run under a compositor with no screen; the window's size)\n"
              << "                 [--js-heap-limit MB] [--memory-ceiling MB]   (a page's script heap; the whole process; 0: none)\n"
              << "                 [--trace-frames]   (every turn of the window's loop that did anything, on stderr: what it cost, and where)\n"
              << "                 [--drive <file>]   (the window driven on the real clock: a line a step, `<ms> click <x> <y>`, `<ms> click-text <text>`, ...)\n"
              << "       " << program << " --script <file> [--update-goldens] [--width N] [--height N]\n"
              << "       " << program << " --render <file.html|url> [-o out.png] [--width N] [--height N]\n"
              << "                 [--max-height N] [--thumbnail small.png [--thumbnail-width N]]\n"
              << "                 [--report out.json] [--gaps out.tsv] [--dump-layout] [--dump-a11y] [--no-scripts] [--script-time ms]\n"
              << "                 [--dump-live-dom prefix]\n"
              << "       " << program << " --bench <file.html|url> [--runs N] [--width N] [--height N] [--report out.json]\n"
              << "       " << program << " --fetch <url>\n"
              << "       " << program << " --dump-dom <file.html>\n"
              << "       " << program << " --font-sampler <output.png> [--font <file.ttf>]\n"
              << "       " << program << " --font-info <file.ttf|file.ttc>\n"
              << "       " << program << " --font-list\n"
              << "       " << program << " --import-theme <folder|manifest.json|file.xpi|file.crx|file.zip> [-o <dir>]\n"
              << "       any mode: --fonts system|builtin   (system, except --script)\n"
              << "       any mode: --add-font <file.ttf>    (repeatable)\n"
              << "       " << program << " --smoke [-o output.png]\n"
              << "\n"
              << "  With a URL or nothing, opens the browser window.\n"
              << "  --theme applies a theme file to the window and to --script; the default is\n"
              << "          themes/default.json beside the executable or its parent, reloaded\n"
              << "          whenever the file changes while the window is open.\n"
              << "  --import-theme converts a Firefox or Chrome theme into a theme of ours, in\n"
              << "          -o's folder or the themes folder of the profile, where the window\n"
              << "          finds it; a theme dropped into that folder is converted the same way.\n"
              << "  --blocklists is the folder of content-blocking lists (filters/*.txt in\n"
              << "          Adblock syntax, nefarious/*.txt sites to keep off), read at start;\n"
              << "          the default is blocklists/ beside the executable or its parent.\n"
              << "  --downloads is where downloads are saved (the window defaults to your\n"
              << "          Downloads folder; --script saves nothing unless told where).\n"
              << "  --profile is the folder the window keeps its session in (the tabs of the\n"
              << "          last run, brought back on the next start): $XDG_CONFIG_HOME/sashfold\n"
              << "          or ~/.config/sashfold on Linux and macOS, %APPDATA%\\Sashfold on Windows.\n"
              << "  --script replays a shell script headlessly and checks its assertions.\n"
              << "  --render lays out the page (local file or live URL) and writes a PNG; a load\n"
              << "          that fails renders the page the window would show. --max-height caps the\n"
              << "          picture, --thumbnail draws the viewport's top small, --report writes a\n"
              << "          JSON account of the load and the render, --gaps counts what the page\n"
              << "          wrote that the engine dropped (unknown properties, skipped at-rules,\n"
              << "          selectors that do not parse, uncaught script errors, custom and\n"
              << "          unknown elements) as kind, item and hits, --dump-layout prints every\n"
              << "          laid-out box and text run with its position and size, --dump-a11y the\n"
              << "          accessibility tree (roles, names, states, bounds), --dump-live-dom\n"
              << "          writes the document as its scripts left it to <prefix>.html and each\n"
              << "          frame's to <prefix>-frame-N.html. The page's\n"
              << "          scripts run first, their timers on a virtual clock given --script-time\n"
              << "          milliseconds (3000); --no-scripts renders the markup alone.\n"
              << "  --bench runs a session on a page the way the window does and times it: first paint, pixels,\n"
              << "          every phase of the shell.s work, a scroll frame, the memory; one JSON, medians over runs.\n"
              << "  --fetch prints the response head through the fetch choke point.\n"
              << "  --dump-dom parses the file and prints the document tree.\n"
              << "  --add-font installs a font file for the page as if the machine had it,\n"
              << "          which is how a render is taken in the font a test is scored in.\n"
              << "  --font-sampler draws the Sashfold Mono QA sheet.\n"
              << "  --smoke renders the paint smoke scene.\n";
    return 2;
}

int font_info(std::string const& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        std::cerr << "error: cannot read " << path << "\n";
        return 1;
    }
    std::vector<std::uint8_t> const bytes((std::istreambuf_iterator<char>(file)),
        std::istreambuf_iterator<char>());
    std::size_t const faces = text::TrueTypeFont::face_count(bytes);
    if (faces == 0) {
        std::cerr << "error: not a TrueType font: " << path << "\n";
        return 1;
    }
    for (std::size_t face = 0; face < faces; ++face) {
        std::optional<text::TrueTypeFont> const font = text::TrueTypeFont::parse(bytes, face);
        if (!font) {
            std::cout << "face " << face << ": malformed\n";
            continue;
        }
        std::size_t outlined = 0;
        std::size_t empty = 0;
        std::size_t malformed = 0;
        std::size_t points = 0;
        for (std::uint32_t glyph = 0; glyph < font->glyph_count(); ++glyph) {
            auto const outline = font->outline(static_cast<std::uint16_t>(glyph));
            if (!outline)
                ++malformed;
            else if (outline->points.empty())
                ++empty;
            else {
                ++outlined;
                points += outline->points.size();
            }
        }
        std::uint16_t const a = font->glyph_index(U'A');
        std::cout << "face " << face << ": " << font->family_name() << " / "
                  << font->subfamily_name() << "\n"
                  << "  units/em " << font->units_per_em() << ", ascender " << font->ascender()
                  << ", descender " << font->descender() << ", line gap " << font->line_gap()
                  << ", x-height " << font->x_height() << ", cap height " << font->cap_height()
                  << "\n"
                  << "  weight " << font->weight_class() << (font->is_italic() ? ", italic" : "")
                  << (font->has_cff() ? ", CFF outlines" : "") << "\n"
                  << "  glyphs " << font->glyph_count() << ": " << outlined << " with outlines, "
                  << empty << " empty, " << malformed << " malformed; " << points << " points\n"
                  << "  cmap: " << font->mapped_code_points() << " code points; 'A' -> glyph " << a
                  << ", advance " << font->advance_width(a) << ", lsb "
                  << font->left_side_bearing(a) << "\n";
    }
    return 0;
}

// Every face the font manager finds on this machine, and how long the
// catalogue took to build.
int font_list()
{
    auto const started = std::chrono::steady_clock::now();
    std::vector<text::FaceInfo> const& faces = text::FontManager::instance().catalogue();
    auto const elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - started);
    for (text::FaceInfo const& face : faces) {
        std::cout << face.family << " / " << face.subfamily << "  (" << face.weight_class
                  << (face.italic ? ", italic" : "") << ")  " << face.path;
        if (face.face_index != 0)
            std::cout << " #" << face.face_index;
        std::cout << "\n";
    }
    std::cout << faces.size() << " faces catalogued in " << elapsed.count() << " ms\n";
    return 0;
}

int fetch_url(std::string const& input, std::optional<std::string> const& profile)
{
    auto const url = net::parse_url(input);
    if (!url) {
        std::cerr << "error: unparseable URL " << input << "\n";
        return 1;
    }
    // With a profile, the revocation lists it keeps are read and kept, as
    // the window does; without one, every list is fetched afresh.
    if (profile)
        platform::set_revocation_directory((std::filesystem::path(*profile) / "cache" / "revocation").string());
    auto const started = std::chrono::steady_clock::now();
    net::FetchResult result = net::fetch(*url);
    double const wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    // What the fetch cost, step by step, on stderr in one line a script can
    // read beside curl's --write-out (the request path's instrument).
    net::FetchTiming const& t = result.timing;
    std::cerr << "timing: resolve " << t.resolve_ms << " connect " << t.connect_ms << " tls " << t.tls_ms
              << " first_byte " << t.first_byte_ms << " body " << t.body_ms << " wall " << wall_ms
              << " requests " << t.requests << " http2 " << t.http2 << " bytes " << t.bytes;
    net::RevocationStats const crl = net::revocation_stats();
    std::cerr << " crl_fetches " << crl.fetches << " crl_ms " << crl.ms << " crl_bytes " << crl.bytes << "\n";
    if (!result.response) {
        std::cerr << "error: " << result.error << "\n";
        return 1;
    }
    std::cout << result.response->status << " " << result.response->status_text << "  ("
              << result.response->final_url.serialize() << ")\n";
    for (net::Header const& header : result.response->headers)
        std::cout << header.name << ": " << header.value << "\n";
    std::cout << "\n[" << result.response->body.size() << " bytes of body";
    // Which protocol carried the exchanges (a redirect may cross from one
    // server to another that speaks the other).
    int const exchanges = result.timing.requests;
    int const over_http2 = result.timing.http2;
    if (exchanges > 0)
        std::cout << (over_http2 == exchanges ? ", over HTTP/2" : over_http2 == 0 ? ", over HTTP/1.1" : ", over HTTP/2 and HTTP/1.1");
    std::cout << "]\n";
    return 0;
}

struct LoadedPage {
    std::string bytes;
    // The type the bytes are parsed as: empty for markup the shell made.
    std::string content_type;
    net::Url url; // where it landed: the base for the page's references
    std::shared_ptr<ui::ShellLoader> loader; // fetches the page's stylesheets with the same session
    // The page's Content Security Policy, from its headers and then its
    // <meta> elements; every fetch and inline block is judged by it.
    std::unique_ptr<net::ContentSecurityPolicy> policy;
    // The sheets and fonts that did not arrive, by kind and URL: each
    // collection of the page's sheets asks for all of them, and one that
    // failed is not asked for again.
    mutable std::set<std::string> sheet_failures;
};

// The page's policy from its response headers, its violations named on
// stderr as the console lines they would be.
std::unique_ptr<net::ContentSecurityPolicy> page_policy(net::Url const& url, std::vector<net::Header> const* headers)
{
    auto policy = std::make_unique<net::ContentSecurityPolicy>(url);
    policy->set_reporter([](std::string_view message) { std::cerr << "console.error: " << message << "\n"; });
    if (headers) {
        for (net::Header const& header : *headers) {
            if (ascii_ci_equals(header.name, "content-security-policy"))
                policy->add_header(header.value, false);
            else if (ascii_ci_equals(header.name, "content-security-policy-report-only"))
                policy->add_header(header.value, true);
        }
        policy->set_cross_origin_policies(*headers);
    }
    return policy;
}

// The policy's say on the page's <style> elements and style attributes,
// for the collector and the resolver.
css::InlineSheetCheck inline_sheet_check(net::ContentSecurityPolicy& policy)
{
    return [&policy](dom::Element const& style, std::string_view text) {
        dom::Attr const* const nonce = style.find_attribute("nonce");
        return !policy.inline_refusal(net::InlineKind::Style, nonce ? nonce->value : std::string(), text);
    };
}

css::StyleAttributeCheck style_attribute_check(net::ContentSecurityPolicy& policy)
{
    return [&policy](dom::Element const&, std::string_view text) {
        return !policy.inline_refusal(net::InlineKind::StyleAttribute, {}, text);
    };
}

// The blocklists folder the render and bench modes' loaders read, set from
// the command line before either runs; empty reads none.
std::string render_blocklists_path;

// The ceiling on each page's script heap, in bytes: from the machine's
// memory (platform::js_heap_limit_for), or what --js-heap-limit says; 0 is
// none. Every shell a mode makes is given it.
std::size_t js_heap_limit = 0;
// The daily question whether a newer release exists (ui/UpdateCheck.h):
// off with --no-update-check or SASHFOLD_UPDATE_CHECK=0.
bool update_check_wanted = true;
// A proxy the program was started with (--proxy <address>, or "direct" for
// none): in use for the whole run, whatever the settings say.
std::optional<net::ProxyConfig> proxy_asked;
// Whether this program is one that replaces itself with a newer release
// (ui/UpdatePackage.h), found out before its writes are kept to its own
// folders; and the folder it runs from.
bool replaces_itself = false;

// Every turn of the window's loop that did anything says on stderr what it
// cost and where (--trace-frames, or SASHFOLD_TRACE_FRAMES in the
// environment); a turn of a quarter of a second or more always does.
bool trace_frames = false;

// What a driven window does by itself, and when (--drive): one step a line
// of the file, `<milliseconds> <command> [<arguments>]`, the time counted
// from the window's start on the real clock. A step goes in through the door
// the window's own events use, so what follows is what a reader's hand gets.
//
//   click <x> <y>          move <x> <y>          wheel <x> <y> <notches>
//   press <x> <y>          release <x> <y>       (a drag: a press, moves, a release)
//   click-text <text>      type <text>           key enter|escape|... or a chord: ctrl+t, ctrl+shift+t, alt+left
//   navigate <typed>       text <file>           frame <file>
//   gaps <file>
//
// `text` writes the page's laid-out text and its console beside the frames
// (--frames-to), `frame` the frame last shown, `gaps` what the pages wrote
// so far that the engine dropped (the census of --render --gaps).
struct DriveStep {
    double at_ms = 0;
    std::string command;
    std::string argument;
};
std::vector<DriveStep> drive_steps;

// Each tab's page in an engine of its own, the shell the window calls
// keeping the chrome alone (ui::Browser::set_pages_in_engines). In the
// window every engine has a thread of its own, so that nothing of a page is
// done by the window's thread; SASHFOLD_ENGINES=0 in the environment gives
// the window a shell that is whole, as it was, to compare with. A script is
// run twice — by a whole shell and then by one whose pages are in engines,
// called in place on the script's clock — and passes when both do: what a
// reader sees must be the same either way. SASHFOLD_ENGINES=1 or =0 runs a
// script the one way alone.
enum class Engines { Unsaid, Off, On };
Engines engines = Engines::Unsaid;

bool read_drive_file(std::string const& path)
{
    std::ifstream file(path);
    if (!file)
        return false;
    for (std::string line; std::getline(file, line);) {
        std::istringstream words(line);
        DriveStep step;
        if (!(words >> step.at_ms >> step.command))
            continue; // a blank line, or a comment
        std::getline(words, step.argument);
        std::size_t const first = step.argument.find_first_not_of(" \t");
        step.argument = first == std::string::npos ? std::string() : step.argument.substr(first);
        while (!step.argument.empty() && (step.argument.back() == '\r' || step.argument.back() == ' '))
            step.argument.pop_back();
        drive_steps.push_back(std::move(step));
    }
    std::stable_sort(drive_steps.begin(), drive_steps.end(),
        [](DriveStep const& a, DriveStep const& b) { return a.at_ms < b.at_ms; });
    return true;
}

net::Blocklists load_blocklists(std::string const& path);
ui::Theme load_theme(std::string const& path);

std::unique_ptr<ui::ShellLoader> make_render_loader()
{
    auto loader = std::make_unique<ui::ShellLoader>();
    loader->set_blocklists(load_blocklists(render_blocklists_path));
    return loader;
}

// A --render / --bench input as a URL: one as typed, anything else as a
// local file.
std::optional<net::Url> input_url(std::string const& source)
{
    std::optional<net::Url> url;
    if (source.starts_with("http://") || source.starts_with("https://") || source.starts_with("file:")
        || source.starts_with("data:")) {
        url = net::parse_url(source);
    } else {
        std::error_code error;
        std::string generic = std::filesystem::absolute(source, error).generic_string();
        if (!generic.starts_with("/"))
            generic = "/" + generic;
        url = net::parse_url("file://" + generic);
    }
    if (!url)
        std::cerr << "error: unparseable input " << source << "\n";
    return url;
}

// Why a subresource did not arrive: the fetch error, or the status.
std::string describe_failure(net::FetchResult const& result)
{
    if (!result.response)
        return result.error;
    return "status " + std::to_string(result.response->status);
}

// The page's stylesheets — or, with the kind said, its fonts — fetched
// through its own session under its policy's guard; a failure is named on
// stderr and counted when a counter is given.
css::SheetFetcher sheet_fetcher(LoadedPage const& page, int* failures = nullptr,
    net::ResourceKind kind = net::ResourceKind::Stylesheet)
{
    return [&page, failures, kind](net::Url const& url, std::string_view nonce) -> std::optional<css::FetchedSheet> {
        std::string const failure_key = (kind == net::ResourceKind::Font ? "font " : "sheet ") + url.serialize();
        if (page.sheet_failures.contains(failure_key))
            return std::nullopt;
        net::RequestGuard const guard = page.policy ? page.policy->guard(kind, std::string(nonce)) : net::RequestGuard {};
        net::FetchResult result = page.loader->load_subresource(url, page.url, ui::default_referrer(&page.url, url), kind, guard);
        if (!result.response || result.response->status != 200) {
            page.sheet_failures.insert(failure_key);
            std::cerr << (kind == net::ResourceKind::Font ? "font " : "stylesheet ") << url.serialize() << ": "
                      << describe_failure(result) << "\n";
            if (failures)
                ++*failures;
            return std::nullopt;
        }
        std::string const* type = net::find_header(result.response->headers, "content-type");
        return css::FetchedSheet { std::move(result.response->body), type ? *type : "" };
    };
}

// The page's images, fetched through its own session.
ui::ImageFetcher image_fetcher(LoadedPage const& page, int* failures = nullptr)
{
    return [&page, failures](net::Url const& url) -> std::optional<std::vector<std::uint8_t>> {
        net::RequestGuard const guard = page.policy ? page.policy->guard(net::ResourceKind::Image) : net::RequestGuard {};
        net::FetchResult result = page.loader->load_subresource(url, page.url, ui::default_referrer(&page.url, url), net::ResourceKind::Image, guard);
        if (!result.response || result.response->status != 200) {
            std::cerr << "image " << url.serialize() << ": " << describe_failure(result) << "\n";
            if (failures)
                ++*failures;
            return std::nullopt;
        }
        return std::move(result.response->body);
    };
}

// Every picture the page will want asked for at once, as the window asks
// (the same walk with nothing fetched names them), each handed to `decodes`
// on the loader's thread the moment it arrives. A picture the page's policy
// refuses is not asked for; the pass after this judges every one again.
void ask_pictures_ahead(LoadedPage const& page, dom::Document const& document, css::StyleMap const& styles,
    css::MediaContext const& media, layout::EmbeddedStates const* embedded, std::shared_ptr<ui::PictureDecodes> const& decodes)
{
    if (!page.loader || (page.url.scheme != "http" && page.url.scheme != "https"))
        return;
    std::vector<net::Url> wanted;
    ui::ImageFetcher const note = [&wanted](net::Url const& url) -> std::optional<std::vector<std::uint8_t>> {
        wanted.push_back(url);
        return std::nullopt;
    };
    ui::collect_images(document, &page.url, note, media, embedded);
    ui::collect_background_images(styles, note);
    for (net::Url const& asked : wanted) {
        net::Url url = asked;
        if (page.policy) {
            if (page.policy->upgrade_insecure_requests())
                url = net::upgraded_insecure(url);
            if (!page.policy->empty() && !page.policy->allows_quietly(net::ResourceKind::Image, url))
                continue;
        }
        page.loader->prefetch(url, page.url, ui::default_referrer(&page.url, url), net::ResourceKind::Image, {},
            [held = std::weak_ptr<ui::PictureDecodes>(decodes), name = asked.serialize(true)](net::FetchResult const& result) {
                if (!result.response || result.response->status != 200)
                    return;
                if (std::shared_ptr<ui::PictureDecodes> const kept = held.lock())
                    kept->offer(name, result.response->body);
            });
    }
}

// The page's frames and what their documents fetch, through its own
// session: a frame's document, an object's or an embed's whatever its status,
// which goes with it, as a window shows a server's error page in a frame, and
// anything else only when it arrived.
ui::FrameFetcher frame_fetcher(LoadedPage const& page)
{
    return [&page](net::Url const& url, net::Url const&, net::ResourceKind kind,
               net::RequestGuard const& guard, dom::Element const*) -> std::optional<ui::FrameResponse> {
        net::FetchResult result = page.loader->load_subresource(url, page.url, ui::default_referrer(&page.url, url), kind, guard);
        bool const document = kind == net::ResourceKind::Subdocument || kind == net::ResourceKind::Object;
        if (!result.response || (!document && result.response->status != 200)) {
            std::cerr << (document ? "frame " : "frame resource ") << url.serialize() << ": "
                      << describe_failure(result) << "\n";
            return std::nullopt;
        }
        std::string const* const type = net::find_header(result.response->headers, "content-type");
        return ui::FrameResponse { std::move(result.response->body), type ? *type : "", result.response->final_url,
            std::move(result.response->headers), result.response->status };
    };
}

std::string host_of(net::Url const& url)
{
    return url.has_host() && !url.host.empty() ? url.serialize_host() : url.serialize();
}

// The document's <title>, its whitespace collapsed.
std::string document_title(dom::Node const& node)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_html("title")) {
            std::string text;
            for (dom::Node const* child : element.children()) {
                if (child->is_text())
                    text += static_cast<dom::Text const*>(child)->data;
            }
            std::string out;
            bool pending_space = false;
            for (char const c : text) {
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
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
    }
    for (dom::Node const* child : node.children()) {
        std::string title = document_title(*child);
        if (!title.empty())
            return title;
    }
    return {};
}

// A --render load with the shell's answer to whatever went wrong: a fetch
// that failed renders the error page (the certificate page when validation
// failed), a type the engine cannot show renders the text or the
// unsupported-content page — so a picture always results, of what the
// window would show.
struct RenderLoad {
    LoadedPage page;
    std::string outcome = "document"; // document, text, unsupported, certificate-error, error
    int status = 0; // the HTTP status; 0 when nothing answered
    std::string error; // the loader's, when nothing answered
    std::string content_type;
    std::size_t bytes = 0; // of the response body
    double fetch_ms = 0;
};

std::optional<RenderLoad> load_for_render(std::string const& source, std::shared_ptr<ui::ShellLoader> session = nullptr)
{
    using clock = std::chrono::steady_clock;
    std::optional<net::Url> const url = input_url(source);
    if (!url)
        return std::nullopt;
    RenderLoad load;
    load.page.url = *url;
    // A page a script navigated to keeps the session (its cookies, its
    // connections) of the page it came from.
    load.page.loader = session ? std::move(session) : std::shared_ptr<ui::ShellLoader>(make_render_loader());
    load.page.policy = page_policy(*url, nullptr);
    auto const started = clock::now();
    net::FetchResult result = load.page.loader->load(*url, "", false);
    load.fetch_ms = std::chrono::duration<double, std::milli>(clock::now() - started).count();
    if (!result.response) {
        std::string const host = host_of(*url);
        load.error = result.error;
        if (result.error.find("certificate validation failed") != std::string::npos) {
            load.outcome = "certificate-error";
            load.page.bytes = ui::certificate_error_page(host, url->serialize());
        } else {
            load.outcome = "error";
            load.page.bytes
                = ui::error_page("Sashfold can't reach " + host, result.error, url->serialize());
        }
        std::cerr << "error: " << result.error << "\n";
        return load;
    }
    net::FetchResponse& response = *result.response;
    load.status = response.status;
    load.page.url = response.final_url;
    load.page.policy = page_policy(response.final_url, &response.headers);
    load.bytes = response.body.size();
    if (std::string const* const type = net::find_header(response.headers, "content-type"))
        load.content_type = *type;
    if (url->scheme != "file")
        std::cerr << "fetched " << response.final_url.serialize() << " (" << response.status << ", "
                  << response.body.size() << " bytes)\n";
    ui::DocumentKind const kind = ui::document_kind(load.content_type,
        std::string_view(reinterpret_cast<char const*>(response.body.data()), response.body.size()));
    std::string const address = response.final_url.serialize();
    if (kind == ui::DocumentKind::Page) {
        load.page.bytes.assign(response.body.begin(), response.body.end());
        load.page.content_type = load.content_type;
    } else if (kind == ui::DocumentKind::Text) {
        load.outcome = "text";
        load.page.bytes = ui::text_page(response.final_url, response.body, load.content_type);
    } else if (kind == ui::DocumentKind::Image) {
        load.outcome = "image";
        load.page.bytes = ui::image_document_page(address, ui::download_file_name(nullptr, response.final_url));
    } else if (kind == ui::DocumentKind::Media) {
        load.outcome = "media";
        load.page.bytes = ui::media_document_page(address, ui::download_file_name(nullptr, response.final_url));
    } else {
        load.outcome = "unsupported";
        load.page.bytes = ui::unsupported_content_page(response.final_url.serialize(),
            load.content_type, response.body.size());
    }
    return load;
}

// What --render leaves beside the picture when asked.
// The loader's account of a page's network, by what was fetched, as the
// reports write it: every kind's fetches, what the cache answered, what
// failed, the exchanges and the bytes on the wire, and the milliseconds
// of each step, summed.
std::string census_json(ui::ShellLoader::Census const& network)
{
    auto const kind_json = [](ui::ShellLoader::Census::Kind const& kind) {
        net::FetchTiming const& t = kind.timing;
        std::ostringstream text;
        text << "{ \"fetches\": " << kind.fetches << ", \"cached\": " << kind.cached << ", \"failed\": " << kind.failed
             << ", \"requests\": " << t.requests << ", \"reused\": " << t.reused << ", \"bytes\": " << t.bytes
             << ", \"ms\": { \"resolve\": " << static_cast<long>(t.resolve_ms + 0.5)
             << ", \"connect\": " << static_cast<long>(t.connect_ms + 0.5)
             << ", \"tls\": " << static_cast<long>(t.tls_ms + 0.5)
             << ", \"first_byte\": " << static_cast<long>(t.first_byte_ms + 0.5)
             << ", \"body\": " << static_cast<long>(t.body_ms + 0.5)
             << ", \"total\": " << static_cast<long>(t.total_ms + 0.5)
             << ", \"waited\": " << static_cast<long>(kind.waited_ms + 0.5) << " } }";
        return text.str();
    };
    std::ostringstream out;
    out << "{ \"total\": " << kind_json(network.total()) << ",\n    \"by_kind\": {\n"
        << "      \"document\": " << kind_json(network.document) << ",\n"
        << "      \"subdocument\": " << kind_json(network.subdocument) << ",\n"
        << "      \"stylesheet\": " << kind_json(network.stylesheet) << ",\n"
        << "      \"script\": " << kind_json(network.script) << ",\n"
        << "      \"image\": " << kind_json(network.image) << ",\n"
        << "      \"font\": " << kind_json(network.font) << ",\n"
        << "      \"xhr\": " << kind_json(network.xhr) << ",\n"
        << "      \"other\": " << kind_json(network.other) << "\n"
        << "    } }";
    return out.str();
}

struct RenderExtras {
    std::string report; // a JSON account of the load and the render
    std::string thumbnail; // a small PNG of the viewport's top
    int thumbnail_width = 320;
    int max_height = 0; // a cap on the picture's height; 0 keeps the page's
    bool dump_layout = false; // print the fragment tree after layout
    bool dump_a11y = false; // print the accessibility tree after layout
    bool scripts = true; // run the page's scripts before laying it out
    double script_time_ms = 3000; // how much virtual time the page's timers get
    std::string gaps; // a census of what the page wrote that the engine dropped
    std::string live_dom; // where the documents go as the scripts left them: <this>.html, <this>-frame-N.html
    // A navigation the page's script asks for while it loads (a challenge
    // handing over to the page it guarded, a location.replace) is followed
    // as the window follows it, with the same session, up to three times;
    // the report's times run from the first page's start.
    int navigations = 0;
    std::optional<std::chrono::steady_clock::time_point> started;
    std::shared_ptr<ui::ShellLoader> session;
};

// --gaps: what a page wrote that the engine dropped, counted while it loads
// and renders: the properties, at-rules and selectors the style system
// skipped, uncaught script errors, custom elements (never upgraded) and tags
// HTML does not define. Written as `kind \t item \t hits`, one row each.
struct GapCensus {
    std::mutex lock;
    std::map<std::pair<std::string, std::string>, long> hits;

    void note(std::string_view kind, std::string_view item)
    {
        std::lock_guard<std::mutex> const guard(lock);
        ++hits[{ std::string(kind), std::string(item) }];
    }
};

// The elements HTML defines, with the obsolete ones it still parses and
// styles; applet, bgsound, blink, isindex, keygen, multicol, nextid and
// spacer are HTMLUnknownElement in the standard and so are left out.
bool html_defines(std::string_view name)
{
    static constexpr std::string_view const names[] = {
        "a", "abbr", "address", "area", "article", "aside", "audio", "b", "base", "bdi", "bdo", "blockquote",
        "body", "br", "button", "canvas", "caption", "cite", "code", "col", "colgroup", "data", "datalist", "dd",
        "del", "details", "dfn", "dialog", "div", "dl", "dt", "em", "embed", "fieldset", "figcaption", "figure",
        "footer", "form", "h1", "h2", "h3", "h4", "h5", "h6", "head", "header", "hgroup", "hr", "html", "i",
        "iframe", "img", "input", "ins", "kbd", "label", "legend", "li", "link", "main", "map", "mark", "menu",
        "meta", "meter", "nav", "noscript", "object", "ol", "optgroup", "option", "output", "p", "picture", "pre",
        "progress", "q", "rp", "rt", "ruby", "s", "samp", "script", "search", "section", "select", "selectedcontent",
        "slot", "small", "source", "span", "strong", "style", "sub", "summary", "sup", "table", "tbody", "td",
        "template", "textarea", "tfoot", "th", "thead", "time", "title", "tr", "track", "u", "ul", "var", "video",
        "wbr", "acronym", "basefont", "big", "center", "dir", "font", "frame", "frameset", "listing", "marquee",
        "menuitem", "nobr", "noembed", "noframes", "param", "plaintext", "rb", "rtc", "strike", "tt", "xmp",
    };
    return std::find(std::begin(names), std::end(names), name) != std::end(names);
}

void census_elements(dom::Node const& node, GapCensus& census)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_html()) {
            std::string const& name = element.local_name();
            if (name.find('-') != std::string::npos)
                census.note("html custom element", name);
            else if (!html_defines(name))
                census.note("html unknown element", name);
        }
    }
    for (dom::Node const* child : node.children())
        census_elements(*child, census);
}

bool write_gaps(std::string const& path, GapCensus const& census)
{
    std::ofstream out(path, std::ios::binary);
    for (auto const& [key, count] : census.hits) {
        std::string item;
        for (char const c : key.second)
            item += c == '\t' || c == '\n' || c == '\r' ? ' ' : c;
        out << key.first << '\t' << item << '\t' << count << '\n';
    }
    return static_cast<bool>(out);
}

// The fragment tree as text, one box per line — the instrument for a
// layout question: what box is where, how big, on which baseline.
// --dump-live-dom: a document as its scripts left it, and then each of its
// frames' the same way, numbered in tree order: what a page built is often
// not what it was sent, and a frame's document is nowhere else to be read.
void dump_live_dom(bindings::Realm& realm, std::string const& prefix, int& frames)
{
    std::string const path = frames == 0 ? prefix + ".html" : prefix + "-frame-" + std::to_string(frames) + ".html";
    std::ofstream out(path, std::ios::binary);
    out << "<!-- " << realm.url().serialize() << " -->\n" << html::serialize_children(realm.document());
    std::cerr << "wrote " << path << " (" << realm.url().serialize().substr(0, 100) << ")\n";
    std::vector<dom::Node const*> pending { &realm.document() };
    while (!pending.empty()) {
        dom::Node const* const node = pending.back();
        pending.pop_back();
        if (node->is_element()) {
            auto const& element = static_cast<dom::Element const&>(*node);
            if (bindings::is_navigable_container(element)) {
                if (bindings::Realm* const inner = realm.frame_realm(element)) {
                    ++frames;
                    dump_live_dom(*inner, prefix, frames);
                }
            }
        }
        std::vector<dom::Node*> const& children = node->children();
        for (auto it = children.rbegin(); it != children.rend(); ++it)
            pending.push_back(*it);
    }
}

void dump_fragments(layout::Fragment const& fragment, int depth)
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
    if (fragment.scroll_extent_x() > 0 || fragment.scroll_extent_y() > 0) {
        std::ostringstream range;
        range << " scrolls " << fragment.scroll_range_x << "x" << fragment.scroll_range_y;
        if (fragment.scroll_least_x < 0 || fragment.scroll_least_y < 0)
            range << " from " << fragment.scroll_least_x << "x" << fragment.scroll_least_y;
        flags += range.str();
    }
    std::cout << indent << name << " @ " << fragment.x << "," << fragment.y << " " << fragment.width << "x"
              << fragment.height;
    if (fragment.last_baseline)
        std::cout << " baseline " << *fragment.last_baseline;
    std::cout << flags << "\n";
    for (layout::TextRun const& run : fragment.runs) {
        std::cout << indent << "  \"" << to_utf8(run.text) << "\" @ " << run.x << "," << run.baseline_y
                  << " w " << run.width << "\n";
    }
    for (layout::Fragment const& child : fragment.children)
        dump_fragments(child, depth + 1);
}

std::string json_string(std::string_view text)
{
    std::string out = "\"";
    for (unsigned char const c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20) {
                char buffer[8];
                std::snprintf(buffer, sizeof buffer, "\\u%04x", c);
                out += buffer;
            } else {
                out += static_cast<char>(c);
            }
        }
    }
    out += '"';
    return out;
}

std::string utc_now()
{
    std::time_t const now = std::time(nullptr);
    char buffer[32] = {};
    if (std::strftime(buffer, sizeof buffer, "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&now)) == 0)
        return "";
    return buffer;
}

void count_text(layout::Fragment const& fragment, std::size_t& runs, std::size_t& characters)
{
    runs += fragment.runs.size();
    for (layout::TextRun const& run : fragment.runs)
        characters += run.text.size();
    for (layout::Fragment const& child : fragment.children)
        count_text(child, runs, characters);
}

long whole_ms(std::chrono::steady_clock::duration duration)
{
    return static_cast<long>(std::chrono::duration<double, std::milli>(duration).count() + 0.5);
}

// What a page's stylesheets ask for that the engine does not do yet, as
// declaration counts per feature — the report's account of why a render
// may look wrong, and the ranking of what to write next by pages asking.
using FeatureCensus = std::map<std::string, long>;

std::string lowercase_ascii(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char const c : text)
        out += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    return out;
}

void census_values(std::vector<css::ComponentValue> const& values, FeatureCensus& census)
{
    for (css::ComponentValue const& value : values) {
        if (value.is_function()) {
            census_values(value.function().values, census);
        } else if (value.is_block()) {
            census_values(value.block().values, census);
        }
    }
}

void census_declaration(css::Declaration const& declaration, FeatureCensus& census)
{
    std::string const name = lowercase_ascii(declaration.name);
    std::string first_ident;
    for (css::ComponentValue const& value : declaration.value) {
        if (value.is_token(css::Token::Type::Ident) && first_ident.empty())
            first_ident = lowercase_ascii(value.token().value);
    }
    if (name.starts_with("--"))
        return; // custom properties are written; what they hold is counted where it is used
    if (name == "position" || name == "z-index")
        return; // positioning and z-index are written
    if (name == "display" && first_ident == "inline-block")
        return; // inline-block is written
    else if (name == "display" && first_ident == "contents")
        return; // display: contents is written
    else if (name == "transform" || name == "translate" || name == "rotate" || name == "scale" || name == "transform-origin"
        || name == "transform-box" || name == "transform-style" || name == "backface-visibility" || name == "perspective-origin"
        || name == "-webkit-transform" || name == "-webkit-transform-origin" || name == "-webkit-transform-style"
        || name == "-webkit-backface-visibility" || name == "-webkit-perspective-origin")
        return; // transforms are drawn
    else if (name.starts_with("animation") || name.starts_with("transition"))
        return; // animations and transitions are written
    else if (name == "vertical-align")
        return; // vertical-align is written
    else if (name.starts_with("border") && name.find("radius") != std::string::npos)
        return; // rounded corners are drawn
    else if (name == "box-shadow" || name == "text-shadow")
        return; // shadows are drawn
    else if (name == "filter" || name == "backdrop-filter" || name == "clip-path" || name == "mask")
        ++census["effects"];
    else if (name == "text-transform")
        return; // text-transform is written
    else if (name == "text-overflow")
        return; // text-overflow is written
    else if (name == "columns" || name == "column-count" || name == "column-width")
        ++census["multi-column"];
    else if (name == "object-fit" || name == "aspect-ratio")
        return; // object-fit and aspect-ratio are written
    else if (name == "outline" || name.starts_with("outline-"))
        return; // outlines are drawn
    else if (name == "direction" || name == "writing-mode")
        return; // both are written, and the bidirectional algorithm under them
    if (name != "src")
        census_values(declaration.value, census);
}

void census_rules(std::vector<css::Rule> const& rules, FeatureCensus& census)
{
    for (css::Rule const& rule : rules) {
        if (rule.is_qualified()) {
            for (css::Declaration const& declaration : rule.qualified().declarations)
                census_declaration(declaration, census);
            census_rules(rule.qualified().child_rules, census);
        } else if (rule.is_at_rule()) {
            std::string const name = lowercase_ascii(rule.at_rule().name);
            // A font face's descriptors are no page feature to count: every
            // format its sources name is read.
            if (name == "font-face")
                continue;
            if (name == "supports" || name == "layer" || name == "container" || name == "scope")
                ++census["at-rules"];
            census_rules(rule.at_rule().child_rules, census);
        } else if (rule.is_nested_declarations()) {
            for (css::Declaration const& declaration : rule.nested_declarations().declarations)
                census_declaration(declaration, census);
        }
    }
}

FeatureCensus feature_census(std::vector<css::SheetSource> const& sheets)
{
    FeatureCensus census;
    for (css::SheetSource const& sheet : sheets)
        census_rules(css::parse_stylesheet(sheet.text).rules, census);
    return census;
}

// --scale: the display the headless modes render for, in device px per CSS
// px; the viewport they are given is in device px, as a window's is.
float g_device_scale = 1.0f;

int render_page(std::string const& path, std::string const& output, int viewport_width,
    int viewport_height, RenderExtras const& extras)
{
    using clock = std::chrono::steady_clock;
    auto const started = extras.started.value_or(clock::now());
    // When the current turn of the page's event loop began: a script is
    // stopped after ten seconds of one turn, the window's own rule, so that
    // a render shows what the window would and not a budget of its own.
    auto turn_started = started;
    std::optional<RenderLoad> const load = load_for_render(path, extras.session);
    if (!load)
        return 1;
    // Where the page's script asked to go, if it did: the first such ask.
    std::optional<net::Url> navigated;
    LoadedPage const& loaded = load->page;
    css::MediaContext const media { static_cast<float>(viewport_width),
        static_cast<float>(viewport_height), g_device_scale };
    auto const t0 = clock::now();
    int sheet_failures = 0;
    int image_failures = 0;
    GapCensus gap_census;
    bool const counting_gaps = !extras.gaps.empty();
    struct GapSinkReset {
        ~GapSinkReset() { css::set_gap_sink(nullptr); }
    } const gap_sink_reset;
    if (counting_gaps)
        css::set_gap_sink([&gap_census](std::string_view kind, std::string_view item) { gap_census.note(kind, item); });
    // The page is parsed with its scripts running. Timers run on a virtual
    // clock afterwards, up to the budget: what the page does in its first
    // seconds, without waiting for them. A script that asks for a box gets
    // the page laid out as it stands.
    auto document = std::make_unique<dom::Document>();
    bindings::LayoutOracle oracle(*document, loaded.url, sheet_fetcher(loaded), media,
        sheet_fetcher(loaded, nullptr, net::ResourceKind::Font));
    oracle.set_policy(loaded.policy.get());
    std::unique_ptr<bindings::Realm> realm;
    double script_clock = 0;
    // The page's Date moves with the timers' clock, as in a browser.
    js::DateFollows const date_follows([&script_clock] { return script_clock; });
    if (extras.scripts) {
        bindings::HostHooks hooks;
        hooks.policy = loaded.policy.get();
        if (loaded.policy)
            hooks.cross_origin_isolated = net::cross_origin_isolated(loaded.policy->opener_policy(), loaded.policy->embedder_policy(), loaded.policy->document_url());
        hooks.fetch_script = [&loaded](net::Url const& url, net::RequestGuard const& guard) -> std::optional<bindings::FetchedScript> {
            net::FetchResult result = loaded.loader->load_subresource(url, loaded.url, ui::default_referrer(&loaded.url, url), net::ResourceKind::Script, guard);
            if (!result.response || result.response->status != 200) {
                std::cerr << "script " << url.serialize() << ": " << describe_failure(result) << "\n";
                return std::nullopt;
            }
            std::string const* const type = net::find_header(result.response->headers, "content-type");
            return bindings::FetchedScript(std::string(result.response->body.begin(), result.response->body.end()), type ? *type : std::string());
        };
        hooks.fetch_resource = [&loaded](net::Url const& url, net::ResourceRequest const& request, net::RequestGuard const& guard) {
            return loaded.loader->load_resource(url, loaded.url, ui::default_referrer(&loaded.url, url), request, guard);
        };
        hooks.prefetch_script = [&loaded](net::Url const& url) {
            loaded.loader->prefetch(url, loaded.url, ui::default_referrer(&loaded.url, url), net::ResourceKind::Script);
        };
        hooks.open_websocket = [&loaded](net::WebSocket::Request request, net::WebSocket::Events events, net::RequestGuard const& guard,
                                   std::string& refused) -> std::shared_ptr<net::WebSocket> {
            if (!loaded.loader) {
                refused = "no loader";
                return nullptr;
            }
            return loaded.loader->open_websocket(std::move(request), std::move(events), loaded.url, guard, refused);
        };
        hooks.now = [&script_clock] { return script_clock; };
        // document.cookie reads and writes the session's jar, as the window's
        // does: a challenge sets a cookie and reads it back before it passes.
        if (loaded.loader) {
            hooks.cookie_get = [&loaded](net::Url const& asker, net::Url const* first_party) { return loaded.loader->cookies_for(asker, {}, first_party); };
            hooks.cookie_set = [&loaded](net::Url const& asker, net::Url const* first_party, std::string_view line) {
                loaded.loader->set_cookie(asker, line, {}, first_party);
            };
        }
        hooks.should_stop = [&turn_started] { return clock::now() - turn_started > std::chrono::seconds(10); };
        // A render makes no sound: a page's media plays into a device that
        // hears on the page's own clock, so the whole path runs silently.
        hooks.open_audio = [&script_clock](platform::AudioFormat const& format, std::string&) {
            return platform::open_virtual_audio(format, [&script_clock] { return script_clock; });
        };
        oracle.install(hooks);
        hooks.console = [&gap_census, counting_gaps](std::string_view level, std::string_view message) {
            std::cerr << "console." << level << ": " << message << "\n";
            if (counting_gaps && level == "error" && message.starts_with("Uncaught "))
                gap_census.note("script error", message.substr(9));
        };
        hooks.viewport_width = media.width / g_device_scale;
        hooks.viewport_height = media.height / g_device_scale;
        hooks.device_scale = g_device_scale;
        hooks.user_agent = std::string(net::user_agent());
        hooks.navigate = [&navigated](net::Url const& target, std::shared_ptr<net::PostedForm const> const&, bindings::NavigationManner const&) {
            if (!navigated)
                navigated = target;
        };
        hooks.image_decodes = [](std::vector<std::uint8_t> const& bytes) { return ui::decode_image_bytes(bytes).has_value(); };
        // A frame's document gets a realm of its own, by the framing rules the
        // frames are drawn by, unless the page's sandbox keeps scripts off.
        if (loaded.policy->sandbox_allows_scripts()) {
            hooks.frame_document = [&loaded](dom::Element const& iframe, net::Url const& base,
                                       net::ContentSecurityPolicy* policy, std::vector<bindings::FrameAncestor> const& ancestors,
                                       std::optional<net::Url> const& target) {
                return ui::frame_document_for(iframe, base, policy, ancestors, target, frame_fetcher(loaded));
            };
        }
        realm = std::make_unique<bindings::Realm>(*document, loaded.url, std::move(hooks));
        oracle.set_realm(realm.get());
        realm->trace_if_asked();
        // SASHFOLD_PRELUDE=<file.js>: a script run before the page's own, as
        // the window runs it.
        if (char const* const prelude = std::getenv("SASHFOLD_PRELUDE"); prelude != nullptr && prelude[0] != '\0') {
            std::ifstream file(prelude, std::ios::binary);
            std::string const source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            if (!source.empty())
                realm->run(source, "sashfold-prelude");
        }
    }
    // A document sandboxed without allow-scripts parses with scripting off.
    turn_started = clock::now();
    if (realm)
        realm->parse_document(loaded.bytes, loaded.content_type, loaded.policy->sandbox_allows_scripts());
    else
        xml::parse_document_of_type(*document, loaded.bytes, loaded.content_type, nullptr, html::encoding_hints_of(loaded.url));
    if (realm) {
        realm->document_parsed();
        // The page's timers run until its virtual time is spent. The count
        // only stops a runaway: an application that schedules its work in
        // small pieces takes a thousand turns for twenty seconds, and the
        // old cap of two hundred ended it long before its time was up.
        for (int turns = 0; turns < 20000 && !navigated; ++turns) {
            // The sheets a script put in the page, and the load events
            // their elements are owed.
            bool const heard = oracle.announce_sheets();
            if (!realm->has_pending_timers()) {
                if (!heard)
                    break;
                turn_started = clock::now();
                realm->run_pending();
                continue;
            }
            double const due = *realm->next_timer_due();
            if (due > extras.script_time_ms)
                break;
            script_clock = std::max(script_clock, due);
            turn_started = clock::now();
            realm->run_pending();
        }
        // The page asked to go elsewhere, as a challenge does once it has
        // passed: the window would follow, so the render follows, with the
        // session (the cookie the challenge set) carried over.
        // A move within the page (its fragment alone) is no new page.
        bool const elsewhere = navigated && navigated->serialize(true) != loaded.url.serialize(true);
        bool const followable = navigated && (navigated->scheme == "http" || navigated->scheme == "https" || (navigated->scheme == "file" && loaded.url.scheme == "file"));
        if (elsewhere && followable && extras.navigations < 3) {
            std::cerr << "navigated to " << navigated->serialize() << "\n";
            RenderExtras next = extras;
            next.navigations = extras.navigations + 1;
            next.started = started;
            next.session = loaded.loader;
            std::string const target = navigated->serialize();
            oracle.set_realm(nullptr);
            realm.reset();
            return render_page(target, output, viewport_width, viewport_height, next);
        }
        // The virtual clock outruns the video decoder: the pictures due at
        // the moment drawn are waited for.
        realm->settle_video(3000);
    }
    auto const t1 = clock::now();
    bindings::adopt_meta_policies(*loaded.policy, *document);
    std::vector<css::SheetSource> sheets = css::collect_stylesheets(*document, &loaded.url,
        sheet_fetcher(loaded, &sheet_failures), media, inline_sheet_check(*loaded.policy));
    if (loaded.loader) {
        if (std::optional<css::SheetSource> hiding = ui::cosmetic_sheet(loaded.loader->blocklists(), loaded.url, *document))
            sheets.push_back(std::move(*hiding));
    }
    // The page's fonts, each fetched when its text is first laid out.
    css::FontsOnDemand const fonts_on_demand(sheet_fetcher(loaded, &sheet_failures, net::ResourceKind::Font));
    std::vector<text::PageFont> const fonts = fonts_on_demand.collect(sheets, media);
    text::FontManager::instance().set_page_fonts(fonts);
    auto const t2 = clock::now();
    net::Url const base = html::document_base_url(*document, loaded.url);
    css::StyleSet style_set(sheets, media, &base);
    style_set.set_style_attribute_check(style_attribute_check(*loaded.policy));
    css::StyleMap styles = css::resolve_styles(*document, style_set);
    auto const t3 = clock::now();
    // The objects and embeds as the page's realm decided them; without scripts
    // nothing is decided, and each is the replaced box it always was.
    layout::EmbeddedStates const embedded = realm ? bindings::embedded_states(*realm) : layout::EmbeddedStates {};
    // Every picture the page shows is asked for at once, as the window asks,
    // each decoded on the thread that fetched it; the passes below then take
    // them as they come instead of fetching and decoding one at a time.
    std::shared_ptr<ui::PictureDecodes> const decodes = std::make_shared<ui::PictureDecodes>();
    ask_pictures_ahead(loaded, *document, styles, media, realm ? &embedded : nullptr, decodes);
    layout::ImageMap images = ui::collect_images(*document, &loaded.url,
        image_fetcher(loaded, &image_failures), media, realm ? &embedded : nullptr, ui::ImagePass { nullptr, 0, nullptr, {}, decodes.get() });
    // What the page's videos show at the moment it is drawn.
    if (realm) {
        for (bindings::VideoFrame const& frame : realm->video_frames())
            images[frame.element] = layout::PageImage { frame.bitmap, 1 };
    }
    layout::BackgroundImages backgrounds
        = ui::collect_background_images(styles, image_fetcher(loaded, &image_failures), nullptr, decodes.get(), &loaded.url);
    auto const t4 = clock::now();
    // Where the page's scripts left its boxes scrolled: what follows an
    // anchor through one is placed by it. The picture is of the whole page,
    // from its top.
    layout::LaidOutScrolls const laid_scrolls { &oracle.scrolls(), {} };
    layout::LayoutResult page = layout::layout_document(*document, styles,
        static_cast<float>(viewport_width), &images, nullptr, static_cast<float>(viewport_height), g_device_scale,
        realm ? &embedded : nullptr, &backgrounds, nullptr, &laid_scrolls);
    // Container queries answered against the boxes the layout made.
    layout::settle_containers(style_set, page, [&] {
        styles = css::resolve_styles(*document, style_set);
        backgrounds = ui::collect_background_images(styles, image_fetcher(loaded, &image_failures), nullptr, decodes.get(), &loaded.url);
        page = layout::layout_document(*document, styles, static_cast<float>(viewport_width), &images, nullptr,
            static_cast<float>(viewport_height), g_device_scale, realm ? &embedded : nullptr, &backgrounds, nullptr, &laid_scrolls);
    });
    // The boxes the page's scripts scrolled are shown where they left them,
    // and what sticks inside them is stuck again where they stand.
    layout::ScrollOffsets scrolled;
    layout::apply_scroll(page.root, oracle.scrolls(), scrolled);
    if (!scrolled.empty()) {
        layout::ScrollOffset at_origin;
        layout::apply_page_scroll(page, static_cast<float>(viewport_width), static_cast<float>(viewport_height),
            layout::ScrollOffset {}, at_origin, &scrolled);
    }
    // The page's frames: a frame's document under the page's frame-src, what
    // that document fetches under its own policy.
    ui::draw_frames(loaded.url, page, frame_fetcher(loaded), g_device_scale, loaded.policy.get(), nullptr, realm.get());
    text::FontManager::instance().set_page_fonts(fonts);
    auto const t5 = clock::now();
    if (extras.dump_layout) {
        std::cout << "layout " << viewport_width << "x" << viewport_height << ", page height "
                  << page.page_height << "\n";
        dump_fragments(page.root, 0);
    }
    if (extras.dump_a11y) {
        // The accessibility tree of the page as drawn: roles, names,
        // states, properties and bounds, a line a node (a11y/Tree.h).
        a11y::StyleMapSource source(styles, &page.root);
        a11y::Tree tree(*document, &source);
        std::cout << "accessibility tree\n" << tree.dump();
    }
    if (!extras.live_dom.empty() && realm) {
        int frames = 0;
        dump_live_dom(*realm, extras.live_dom, frames);
    }

    int height = std::max(1, static_cast<int>(page.page_height + 0.5f));
    if (extras.max_height > 0)
        height = std::min(height, extras.max_height);
    Bitmap canvas(viewport_width, height, page.canvas_background);
    paint::paint_page(canvas, page, 0, 0, &backgrounds);
    auto const t6 = clock::now();
    if (!write_png(output, canvas)) {
        std::cerr << "error: could not write " << output << "\n";
        return 1;
    }
    std::cout << "wrote " << output << " (" << canvas.width() << "x" << canvas.height() << ")\n";

    if (!extras.thumbnail.empty()) {
        // The viewport's top, as the window would first show it, scaled
        // down; a page shorter than the viewport leaves its canvas color.
        Bitmap view(viewport_width, viewport_height, page.canvas_background);
        view.blit(canvas, 0, 0);
        int const thumb_width = std::max(16, extras.thumbnail_width);
        int const thumb_height = std::max(1, thumb_width * viewport_height / viewport_width);
        Bitmap thumb(thumb_width, thumb_height, page.canvas_background);
        thumb.draw_scaled(view, Rect { 0, 0, thumb_width, thumb_height });
        if (!write_png(extras.thumbnail, thumb)) {
            std::cerr << "error: could not write " << extras.thumbnail << "\n";
            return 1;
        }
    }
    if (!extras.report.empty()) {
        std::size_t runs = 0;
        std::size_t characters = 0;
        count_text(page.root, runs, characters);
        // Of the fonts the page declares, the ones its text is set in: every
        // one that could be had where they are fetched as the sheets are
        // read, the ones the text needed where they are fetched on demand.
        std::size_t fonts_fetched = 0;
        for (text::PageFont const& font : fonts)
            fonts_fetched += !font.waiting || font.waiting->came() ? 1 : 0;
        net::ConnectionPool::Stats const connections = loaded.loader->pool().stats();
        std::ofstream out(extras.report, std::ios::binary);
        out << "{\n"
            << "  \"input\": " << json_string(path) << ",\n"
            << "  \"url\": " << json_string(loaded.url.serialize()) << ",\n"
            << "  \"outcome\": " << json_string(load->outcome) << ",\n"
            << "  \"status\": " << load->status << ",\n"
            << "  \"error\": " << json_string(load->error) << ",\n"
            << "  \"content_type\": " << json_string(load->content_type) << ",\n"
            << "  \"bytes\": " << load->bytes << ",\n"
            << "  \"title\": " << json_string(document_title(*document)) << ",\n"
            << "  \"rendered\": " << json_string(utc_now()) << ",\n"
            << "  \"viewport\": { \"width\": " << viewport_width << ", \"height\": " << viewport_height
            << " },\n"
            << "  \"page_height\": " << static_cast<int>(page.page_height + 0.5f) << ",\n"
            << "  \"picture\": { \"width\": " << canvas.width() << ", \"height\": " << canvas.height()
            << " },\n"
            << "  \"text\": { \"runs\": " << runs << ", \"characters\": " << characters << " },\n"
            << "  \"stylesheets\": { \"count\": " << sheets.size() << ", \"failed\": " << sheet_failures
            << " },\n"
            << "  \"images\": { \"count\": " << images.size() << ", \"failed\": " << image_failures
            << " },\n"
            << "  \"fonts\": " << fonts_fetched << ",\n"
            << "  \"fonts_declared\": " << fonts.size() << ",\n"
            << "  \"blocked\": " << loaded.loader->blocked_requests() << ",\n"
            << "  \"csp\": { \"policies\": " << loaded.policy->policies().size() << ", \"refused\": " << loaded.policy->refusals() << " },\n";
        if (realm) {
            bindings::ScriptStats const& scripts = realm->stats();
            out << "  \"scripts\": { \"run\": " << scripts.scripts_run << ", \"modules\": " << scripts.modules_run << ", \"failed\": " << scripts.scripts_failed
                << ", \"skipped\": " << scripts.scripts_skipped << ", \"external\": " << scripts.external_fetched
                << ", \"external_failed\": " << scripts.external_failed << ", \"timers\": " << scripts.timers_fired
                << ", \"events\": " << scripts.events_dispatched << ", \"errors\": " << scripts.uncaught_errors
                << ", \"ms\": " << static_cast<long>(scripts.script_ms + 0.5)
                << ", \"parse_ms\": " << static_cast<long>(realm->interpreter().account().parse_ms + 0.5)
                << ", \"compile_ms\": " << static_cast<long>(realm->interpreter().account().compile_ms + 0.5)
                << ", \"gc_ms\": " << static_cast<long>(realm->interpreter().heap().account().collect_ms + 0.5)
                << ", \"collections\": " << realm->interpreter().heap().account().collections << " },\n";
            out << "  \"throws\": " << realm->interpreter().throws() << ",\n";
            out << "  \"custom_elements\": { \"defined\": " << scripts.custom_elements_defined
                << ", \"upgraded\": " << scripts.custom_elements_upgraded
                << ", \"failed\": " << scripts.custom_elements_failed << " },\n";
        }
        out
            << "  \"connections\": { \"opened\": " << connections.opened << ", \"reused\": "
            << connections.reused << ", \"retried\": " << connections.retried << ", \"http2_sessions\": "
            << connections.sessions << " },\n";
        // Where the page's network time went, by what was fetched: the
        // loader's account of every fetch it made for this page.
        out << "  \"network\": " << census_json(loaded.loader->census()) << ",\n";
        FeatureCensus const census = feature_census(sheets);
        out << "  \"asks\": {";
        bool first_ask = true;
        for (auto const& [feature, count] : census) {
            out << (first_ask ? " " : ", ") << json_string(feature) << ": " << count;
            first_ask = false;
        }
        out << (first_ask ? "" : " ") << "},\n"
            << "  \"ms\": { \"fetch\": " << static_cast<long>(load->fetch_ms + 0.5)
            << ", \"parse\": " << whole_ms(t1 - t0) << ", \"stylesheets\": " << whole_ms(t2 - t1)
            << ", \"style\": " << whole_ms(t3 - t2) << ", \"images\": " << whole_ms(t4 - t3)
            << ", \"layout\": " << whole_ms(t5 - t4) << ", \"paint\": " << whole_ms(t6 - t5)
            << ", \"total\": " << whole_ms(t6 - started) << " }\n"
            << "}\n";
        if (!out) {
            std::cerr << "error: could not write " << extras.report << "\n";
            return 1;
        }
    }
    if (counting_gaps) {
        census_elements(*document, gap_census);
        if (!write_gaps(extras.gaps, gap_census)) {
            std::cerr << "error: could not write " << extras.gaps << "\n";
            return 1;
        }
    }
    return 0;
}

int dump_dom(std::string const& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        std::cerr << "error: cannot read " << path << "\n";
        return 1;
    }
    std::ostringstream stream;
    stream << file.rdbuf();
    auto document = html::parse_document_bytes(std::move(stream).str());
    std::cout << html::dump_document(*document);
    return 0;
}

// Renders every glyph of Sashfold Mono at several sizes — the standing QA
// sheet for the face.
// The QA sheet for a face: the built-in one by default, or any TrueType
// file, drawn through the same Face interface the page renderer uses. Code
// points the file lacks fall back to the built-in face, so a gap shows as
// a Sashfold Mono glyph rather than nothing.
int font_sampler(std::string const& output, std::string const& font_path)
{
    std::unique_ptr<text::Face> loaded;
    if (!font_path.empty()) {
        std::ifstream file(font_path, std::ios::binary);
        std::vector<std::uint8_t> const bytes((std::istreambuf_iterator<char>(file)),
            std::istreambuf_iterator<char>());
        std::optional<text::TrueTypeFont> parsed = text::TrueTypeFont::parse(bytes);
        if (!parsed) {
            std::cerr << "error: cannot read " << font_path << " as a TrueType font\n";
            return 1;
        }
        loaded = text::make_truetype_face(std::move(*parsed));
    }
    text::Face const& builtin = text::builtin_face();
    text::Face const& font = loaded ? *loaded : builtin;
    auto const draw = [&](Bitmap& canvas, char32_t c, float x, float y, float size, bool bold,
                          bool italic) {
        std::uint32_t const glyph = font.glyph_index(c);
        if (glyph != 0) {
            font.draw_glyph(canvas, glyph, x, y, size, Color::rgb(20, 20, 24), bold, italic);
            return font.advance(glyph, size);
        }
        builtin.draw_glyph(canvas, c, x, y, size, Color::rgb(20, 20, 24), bold, italic);
        return builtin.advance(c, size);
    };
    Bitmap canvas(980, 760, Color::rgb(252, 252, 250));
    std::u32string const rows[] = {
        U"ABCDEFGHIJKLMNOPQRSTUVWXYZ",
        U"abcdefghijklmnopqrstuvwxyz",
        U"0123456789 !\"#$%&'()*+,-./",
        U":;<=>?@[\\]^_`{|}~ •–—‘’“”…�",
        U"← → ↑ ↓ ↔ ↻ × ✓ † ‡ ™ chrome glyphs",
        U"café naïve Straße Ångström Ærø œuvre Łódź Đại þorn Việt ếch ÉCOLE ÑANDÚ",
        U"© ® · ° ± ÷ « » ‹ › ¡ ¿ £ € ¢ ¥ § ¶ µ ¬ ² ³ ¹ ½ ¼ ¾ ¤ ¦ ª º Ｆｕｌｌ",
        U"The quick brown fox jumps over the lazy dog.",
        U"int main() { return \"hi\"; } /* 0xFF */",
    };
    float y = 40;
    for (float size : { 16.0f, 24.0f }) {
        for (std::u32string const& row : rows) {
            float x = 16;
            for (char32_t const c : row)
                x += draw(canvas, c, x, y, size, false, false);
            y += size * 1.4f;
        }
        y += 12;
    }
    // Bold and italic rows.
    for (int variant = 0; variant < 3; ++variant) {
        std::u32string const sample = U"Weight and slant: Hamburgefonstiv 017";
        float x = 16;
        for (char32_t const c : sample)
            x += draw(canvas, c, x, y, 22.0f, variant == 1, variant == 2);
        y += 34;
    }
    if (!write_png(output, canvas)) {
        std::cerr << "error: could not write " << output << "\n";
        return 1;
    }
    std::cout << "wrote " << output << "\n";
    return 0;
}

// Exercises the paint path end to end: opaque fills, clipping at every edge,
// and alpha compositing over both opaque and transparent ground.
int smoke_scene(std::string const& output)
{
    Bitmap canvas(320, 200, Color::rgb(250, 250, 248));
    canvas.fill_rect(Rect { 0, 0, 320, 44 }, Color::rgb(32, 38, 52));
    canvas.fill_rect(Rect { 16, 68, 120, 90 }, Color::rgb(214, 84, 72));
    canvas.fill_rect(Rect { 96, 100, 120, 90 }, Color::rgba(60, 120, 216, 128));
    canvas.fill_rect(Rect { -20, 168, 80, 60 }, Color::rgb(96, 176, 120));
    canvas.fill_rect(Rect { 268, -10, 80, 40 }, Color::rgba(240, 200, 64, 200));
    canvas.fill_round_rect(Rect { 200, 60, 100, 60 }, 14, Color::rgb(60, 60, 70));
    if (!write_png(output, canvas)) {
        std::cerr << "error: could not write " << output << "\n";
        return 1;
    }
    std::cout << "wrote " << output << " (" << canvas.width() << "x" << canvas.height() << ")\n";
    return 0;
}

// The engine's stages timed separately, best and median of several runs,
// painting a viewport-sized slice the way the shell does each frame. The
// perf budgets are checked against these numbers.
// The shell's counters from one moment on: what it had done before is
// taken off, so a page's own work stands alone.
ui::Profile profile_since(ui::Profile const& now, ui::Profile const& base)
{
    ui::Profile d = now;
    d.restyles -= base.restyles;
    d.restyled_elements -= base.restyled_elements;
    d.whole_restyles -= base.whole_restyles;
    d.relayouts -= base.relayouts;
    d.layouts_kept -= base.layouts_kept;
    d.fonts_asked -= base.fonts_asked;
    d.paints -= base.paints;
    d.painted_pixels -= base.painted_pixels;
    d.commit_ms -= base.commit_ms;
    d.sheets_ms -= base.sheets_ms;
    d.fonts_ms -= base.fonts_ms;
    d.style_compile_ms -= base.style_compile_ms;
    d.images_ms -= base.images_ms;
    d.restyle_ms -= base.restyle_ms;
    d.relayout_ms -= base.relayout_ms;
    d.frames_ms -= base.frames_ms;
    d.paint_ms -= base.paint_ms;
    d.scroll_paint_ms -= base.scroll_paint_ms;
    d.scroll_strip_paints -= base.scroll_strip_paints;
    d.view_band_paints -= base.view_band_paints;
    d.view_band_reuses -= base.view_band_reuses;
    d.band_sign_ms -= base.band_sign_ms;
    return d;
}

// The engine's account from one moment on, the same way. What the last
// collection found live is a state, not a sum, and stays as it is.
ui::Browser::EngineAccount engine_since(ui::Browser::EngineAccount const& now, ui::Browser::EngineAccount const& base)
{
    ui::Browser::EngineAccount d = now;
    d.engine_ms -= base.engine_ms;
    d.parse_ms -= base.parse_ms;
    d.bodies_parsed_late -= base.bodies_parsed_late;
    d.late_parse_ms -= base.late_parse_ms;
    d.programs_parsed_ahead -= base.programs_parsed_ahead;
    d.parse_ahead_ms -= base.parse_ahead_ms;
    d.parse_ahead_wait_ms -= base.parse_ahead_wait_ms;
    d.compile_ms -= base.compile_ms;
    d.gc_ms -= base.gc_ms;
    d.collections -= base.collections;
    d.functions_compiled -= base.functions_compiled;
    d.blocks_compiled_to_machine -= base.blocks_compiled_to_machine;
    d.machine_compile_ms -= base.machine_compile_ms;
    d.vm_ms -= base.vm_ms;
    d.natives_ms -= base.natives_ms;
    d.ic_hits -= base.ic_hits;
    d.ic_misses -= base.ic_misses;
    return d;
}

// The engine's account as the reports write it.
std::string engine_json(ui::Browser::EngineAccount const& e)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << "{ \"ms\": " << e.engine_ms << ", \"parse\": " << e.parse_ms
        << ", \"bodies_parsed_late\": " << e.bodies_parsed_late << ", \"late_parse\": " << e.late_parse_ms
        << ", \"parsed_ahead\": " << e.programs_parsed_ahead << ", \"parse_ahead\": " << e.parse_ahead_ms << ", \"parse_ahead_wait\": " << e.parse_ahead_wait_ms
        << ", \"compile\": " << e.compile_ms << ", \"functions_compiled\": " << e.functions_compiled
        << ", \"machine_blocks\": " << e.blocks_compiled_to_machine << ", \"machine_compile\": " << e.machine_compile_ms << ", \"gc\": " << e.gc_ms
        << ", \"collections\": " << e.collections << ", \"gc_longest\": " << e.gc_longest_ms << ", \"run\": " << e.run_ms()
        << ", \"live_cells\": " << e.live_cells << ", \"live_mb\": " << static_cast<double>(e.live_bytes) / (1024.0 * 1024.0)
        << ", \"ic_hits\": " << e.ic_hits << ", \"ic_misses\": " << e.ic_misses << " }";
    return out.str();
}

// The shell's counters as the reports write them.
std::string profile_json(ui::Profile const& p)
{
    std::ostringstream out;
    // (The whole process's, as the styles are shared: not one page's.)
    css::StyleSharingCounts const sharing = css::style_sharing_counts();
    out << std::fixed << std::setprecision(1) << "{ \"restyles\": " << p.restyles
        << ", \"restyled_elements\": " << p.restyled_elements << ", \"whole_restyles\": " << p.whole_restyles
        << ", \"shared_styles\": " << sharing.shared << ", \"styles_kept_to_share\": " << sharing.kept
        << ", \"styles_shared_wrongly\": " << sharing.wrong << ", \"restyle_checks\": " << css::restyle_check_counts().checks
        << ", \"restyle_check_differences\": " << css::restyle_check_counts().differences << ", \"styles_not_shared\": { ";
    {
        bool first = true;
        for (auto const& [why, count] : sharing.unshared) {
            out << (first ? "" : ", ") << "\"" << why << "\": " << count;
            first = false;
        }
    }
    out << " }"
        << ", \"relayouts\": " << p.relayouts << ", \"fonts_asked\": " << p.fonts_asked
        << ", \"paints\": " << p.paints << ", \"painted_pixels\": " << p.painted_pixels << ", \"view_band_paints\": " << p.view_band_paints
        << ", \"view_band_reuses\": " << p.view_band_reuses << ", \"band_runs\": " << p.scroll_strip_paints << ", \"plane_probes\": " << p.plane_probes
        << ", \"plane_paints\": " << p.plane_paints << ", \"paints_with_planes\": " << p.paints_with_planes << ", \"canvas_frames_apart\": " << p.canvas_frames_apart << ", \"ms\": { \"commit\": " << p.commit_ms
        << ", \"sheets\": " << p.sheets_ms
        << ", \"fonts\": " << p.fonts_ms << ", \"compile\": " << p.style_compile_ms
        << ", \"images\": " << p.images_ms << ", \"restyle\": " << p.restyle_ms << ", \"relayout\": " << p.relayout_ms
        << ", \"frames\": " << p.frames_ms << ", \"paint\": " << p.paint_ms << " } }";
    return out.str();
}

// --bench: a whole session on a page, the way the window runs it, timed —
// the moment the page is first on the frame, the moment its scripts have
// had their time and its pictures are on it too, what each phase of the
// shell's work cost, what a wheel notch costs to scroll and paint at the
// window's size, and the memory the page took — written as one JSON in
// the shape of --render's report, with the loader's account of the
// network beside it. Each run is a fresh session, since the cache is the
// loader's and a second run on it is not a first; the summary takes the
// median over the runs. The JSON goes to --report's file, else after the
// summary on stdout.
int bench(std::string const& input, int runs, int viewport_width, int viewport_height, std::string const& report_path,
    std::string const& theme_path, std::string const& blocklists_path, std::string const& downloads)
{
    using clock = std::chrono::steady_clock;
    using ms = std::chrono::duration<double, std::milli>;
    constexpr double script_time_ms = 3000; // the timers' virtual time, as --render gives it
    constexpr int scroll_notches = 20;
    std::optional<net::Url> const url = input_url(input);
    if (!url)
        return 1;
    struct Run {
        double first_paint_ms = 0;
        double pixels_ms = 0;
        bool scrolled = false;
        std::vector<double> scroll_ms; // a notch and the frame after it, each
        std::vector<double> scroll_paint_ms; // the frame alone
        ui::Profile profile;
        ui::ShellLoader::Census network;
        // The engine at the first paint (the page's first turn) and once
        // the timers have run.
        ui::Browser::EngineAccount engine_first;
        ui::Browser::EngineAccount engine;
        std::size_t rss_before = 0;
        std::size_t rss_after = 0;
        std::string title;
        std::string final_url;
        int status = 0;
    };
    auto const median = [](std::vector<double> values) {
        if (values.empty())
            return 0.0;
        std::sort(values.begin(), values.end());
        return values[values.size() / 2];
    };
    auto const largest = [](std::vector<double> const& values) {
        return values.empty() ? 0.0 : *std::max_element(values.begin(), values.end());
    };
    net::Blocklists const lists = load_blocklists(blocklists_path);
    ui::Theme const theme = load_theme(theme_path);
    std::vector<Run> results;
    for (int i = 0; i < std::max(1, runs); ++i) {
        Run run;
        run.rss_before = platform::resident_set_bytes();
        ui::ShellLoader loader;
        loader.set_blocklists(lists);
        ui::Browser browser(loader, theme, viewport_width, viewport_height);
        if (proxy_asked)
            browser.set_proxy_override(proxy_asked);
        browser.set_downloads_directory(downloads);
        browser.set_js_heap_limit(js_heap_limit);
        double clock_ms = 0; // the pages' clock, virtual: the timers run when it says
        browser.set_clock([&clock_ms] { return clock_ms; });
        js::DateFollows const date_follows([&clock_ms] { return clock_ms; });
        browser.frame(); // the new-tab page, before the clock starts
        ui::Profile const base = browser.profile();
        auto const settle = [&browser] {
            for (int round = 0; round < 4; ++round) {
                while (browser.has_pending_load())
                    browser.tick();
                browser.run_scripts();
                if (!browser.has_pending_load())
                    break;
            }
        };
        auto const started = clock::now();
        browser.open(*url);
        // The navigation: the document, and whatever the shell fetches
        // before it shows a page — which comes on another thread, so the
        // first frame that counts is the first after the page is in the tab.
        do {
            browser.tick();
        } while (browser.navigating());
        browser.frame();
        run.first_paint_ms = ms(clock::now() - started).count();
        run.engine_first = browser.engine_account();
        settle();
        // The timers, as --render gives them: each due one runs in turn
        // until the page's virtual time is spent.
        for (int step = 0; step < 200; ++step) {
            std::optional<double> const due = browser.next_timer_ms();
            if (!due || *due > script_time_ms)
                break;
            clock_ms = std::max(clock_ms, *due);
            settle();
        }
        browser.frame();
        run.pixels_ms = ms(clock::now() - started).count();
        run.engine = browser.engine_account();
        run.rss_after = platform::resident_set_bytes();
        // A wheel notch at the content's center, and the frame after it,
        // twenty times: what a reader's scroll costs today.
        Rect const content = browser.chrome_layout().content;
        int const cx = content.x + content.width / 2;
        int const cy = content.y + content.height / 2;
        for (int notch = 0; notch < scroll_notches; ++notch) {
            std::uint64_t const painted = browser.profile().paints;
            auto const t = clock::now();
            browser.wheel(cx, cy, -1);
            browser.frame();
            run.scroll_ms.push_back(ms(clock::now() - t).count());
            run.scroll_paint_ms.push_back(browser.profile().paints > painted ? browser.profile().last_paint_ms : 0.0);
        }
        run.scrolled = browser.scroll_y() > 0;
        run.profile = profile_since(browser.profile(), base);
        run.network = loader.census();
        run.title = browser.page_title();
        if (ui::HistoryEntry const* const entry = browser.current_entry()) {
            run.final_url = entry->final_url.serialize();
            run.status = entry->status;
        }
        results.push_back(std::move(run));
    }

    std::vector<double> first_paints;
    std::vector<double> pixels;
    std::vector<double> scroll_frames;
    std::vector<double> scroll_paints;
    std::vector<double> rss_deltas;
    std::vector<double> network_totals;
    for (Run const& run : results) {
        first_paints.push_back(run.first_paint_ms);
        pixels.push_back(run.pixels_ms);
        scroll_frames.push_back(median(run.scroll_ms));
        scroll_paints.push_back(median(run.scroll_paint_ms));
        rss_deltas.push_back(static_cast<double>(run.rss_after) - static_cast<double>(run.rss_before));
        network_totals.push_back(run.network.total().timing.total_ms);
    }
    Run const& first = results.front();
    std::ostringstream out;
    out << std::fixed << std::setprecision(1);
    out << "{\n"
        << "  \"input\": " << json_string(input) << ",\n"
        << "  \"url\": " << json_string(first.final_url) << ",\n"
        << "  \"title\": " << json_string(first.title) << ",\n"
        << "  \"status\": " << first.status << ",\n"
        << "  \"rendered\": " << json_string(utc_now()) << ",\n"
        << "  \"viewport\": { \"width\": " << viewport_width << ", \"height\": " << viewport_height << " },\n"
        << "  \"runs\": " << results.size() << ",\n"
        << "  \"script_time_ms\": " << static_cast<long>(script_time_ms) << ",\n"
        << "  \"scroll_notches\": " << scroll_notches << ",\n"
        << "  \"median\": { \"first_paint_ms\": " << median(first_paints) << ", \"pixels_ms\": " << median(pixels)
        << ", \"scroll_frame_ms\": " << median(scroll_frames) << ", \"scroll_paint_ms\": " << median(scroll_paints)
        << ", \"network_ms\": " << median(network_totals) << ", \"rss_delta_bytes\": " << static_cast<long long>(median(rss_deltas))
        << " },\n"
        << "  \"run_details\": [\n";
    for (std::size_t i = 0; i < results.size(); ++i) {
        Run const& run = results[i];
        out << "    { \"first_paint_ms\": " << run.first_paint_ms << ", \"pixels_ms\": " << run.pixels_ms
            << ", \"scrolled\": " << (run.scrolled ? "true" : "false")
            << ", \"scroll\": { \"frame_ms\": { \"median\": " << median(run.scroll_ms) << ", \"max\": " << largest(run.scroll_ms)
            << " }, \"paint_ms\": { \"median\": " << median(run.scroll_paint_ms) << ", \"max\": " << largest(run.scroll_paint_ms) << " } },\n"
            << "      \"shell\": " << profile_json(run.profile) << ",\n"
            << "      \"engine_first_paint\": " << engine_json(run.engine_first) << ",\n"
            << "      \"engine\": " << engine_json(run.engine) << ",\n"
            << "      \"rss_bytes\": { \"before\": " << run.rss_before << ", \"after\": " << run.rss_after << " },\n"
            << "      \"network\": " << census_json(run.network) << " }" << (i + 1 < results.size() ? "," : "") << "\n";
    }
    out << "  ]\n}\n";
    std::string const json = out.str();
    if (!report_path.empty()) {
        std::ofstream file(report_path, std::ios::binary);
        file << json;
        if (!file) {
            std::cerr << "error: could not write " << report_path << "\n";
            return 1;
        }
    }
    ui::ShellLoader::Census::Kind const network = first.network.total();
    std::printf("bench: %s at %dx%d, %zu run(s): first paint %.0f ms, pixels %.0f ms, scroll frame %.1f ms "
                "(paint %.1f ms), RSS %+.1f MB — medians\n",
        first.final_url.c_str(), viewport_width, viewport_height, results.size(), median(first_paints), median(pixels),
        median(scroll_frames), median(scroll_paints), median(rss_deltas) / (1024.0 * 1024.0));
    std::printf("  first run: network %.0f ms over %d request(s) (document %.0f, sheets %.0f, scripts %.0f, images %.0f, fonts %.0f, "
                "xhr %.0f); shell sheets %.0f ms, images %.0f, style %.0f (%llu), layout %.0f (%llu), frames %.0f, paint %.0f (%llu)\n",
        network.timing.total_ms, network.timing.requests, first.network.document.timing.total_ms,
        first.network.stylesheet.timing.total_ms, first.network.script.timing.total_ms, first.network.image.timing.total_ms,
        first.network.font.timing.total_ms, first.network.xhr.timing.total_ms, first.profile.sheets_ms, first.profile.images_ms,
        first.profile.restyle_ms, static_cast<unsigned long long>(first.profile.restyles), first.profile.relayout_ms,
        static_cast<unsigned long long>(first.profile.relayouts), first.profile.frames_ms, first.profile.paint_ms,
        static_cast<unsigned long long>(first.profile.paints));
    if (report_path.empty())
        std::fputs(json.c_str(), stdout);
    return 0;
}

// The profile folder the window keeps its session in: the platform's
// configuration directory ($XDG_CONFIG_HOME, else ~/.config, on Linux and
// macOS; %APPDATA% on Windows) plus the program's name, made when
// missing. Empty when neither a home nor the folder can be had.
// The trial this run is, when it is a new build's first start (install_waiting_release, below): ended
// once its window has been up a while, or at a clean exit.
std::string update_trial_to_end()
{
    char const* const named = std::getenv("SASHFOLD_UPDATE_TRIAL");
    return named ? std::string(named) : std::string();
}

// What a profile holds (cookies, the history, what extensions keep) is its
// owner's alone: no other account on the computer may look into the folder.
void keep_from_other_accounts([[maybe_unused]] std::filesystem::path const& folder)
{
#ifndef _WIN32
    std::error_code error;
    std::filesystem::permissions(folder, std::filesystem::perms::group_all | std::filesystem::perms::others_all,
        std::filesystem::perm_options::remove, error);
#endif
}

std::string default_profile_directory()
{
    std::filesystem::path root;
#ifdef _WIN32
    if (char const* const appdata = std::getenv("APPDATA"); appdata && *appdata) {
        root = appdata;
    } else if (char const* const home = std::getenv("USERPROFILE"); home && *home) {
        root = std::filesystem::path(home) / "AppData" / "Roaming";
    } else {
        return {};
    }
    std::filesystem::path const directory = root / "Sashfold";
#else
    if (char const* const xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        root = xdg;
    } else if (char const* const home = std::getenv("HOME"); home && *home) {
        root = std::filesystem::path(home) / ".config";
    } else {
        return {};
    }
    std::filesystem::path const directory = root / "sashfold";
#endif
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (!std::filesystem::is_directory(directory, error))
        return std::string();
    keep_from_other_accounts(directory);
    return directory.string();
}

std::optional<std::string> read_text_file(std::filesystem::path const& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return std::nullopt;
    std::ostringstream text;
    text << file.rdbuf();
    return std::move(text).str();
}

// Written whole or not at all: to a file beside it, then renamed over it.
bool write_text_file_atomically(std::filesystem::path const& path, std::string const& text)
{
    std::filesystem::path const temporary = path.string() + ".tmp";
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file << text;
        if (!file)
            return false;
    }
    std::error_code error;
    std::filesystem::rename(temporary, path, error);
    return !error;
}

// The profile's files are written by a thread of their own: the window's
// thread hands over a file's path and what it is to hold, and goes on — a
// disk that is slow to answer holds no frame. Of what is handed over for
// one file before it is written, the last is what is written; whoever ends
// the writer waits for what it still owes.
class ProfileWriter {
public:
    ProfileWriter()
        : m_thread([this] { run(); })
    {
    }
    ProfileWriter(ProfileWriter const&) = delete;
    ProfileWriter& operator=(ProfileWriter const&) = delete;
    ~ProfileWriter()
    {
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            m_ending = true;
        }
        m_wake.notify_one();
        m_thread.join();
    }
    void write(std::filesystem::path const& path, std::string text)
    {
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            m_owed[path.string()] = Owed { std::move(text), nullptr };
        }
        m_wake.notify_one();
    }
    // The same for a text that is made here, on the writer's thread, by
    // something that may be called from any: a long file — the history —
    // then costs the window's thread nothing.
    void write(std::filesystem::path const& path, std::function<std::string()> make)
    {
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            m_owed[path.string()] = Owed { {}, std::move(make) };
        }
        m_wake.notify_one();
    }

private:
    void run()
    {
        for (;;) {
            std::map<std::string, Owed> batch;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_wake.wait(lock, [this] { return m_ending || !m_owed.empty(); });
                if (m_owed.empty())
                    return; // ending, with nothing owed
                batch.swap(m_owed);
            }
            for (auto const& [path, owed] : batch) {
                if (!write_text_file_atomically(path, owed.make ? owed.make() : owed.text))
                    std::cerr << "sashfold: could not write " << path << "\n";
            }
        }
    }
    struct Owed {
        std::string text;
        std::function<std::string()> make; // or the text is what this gives
    };
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::map<std::string, Owed> m_owed;
    bool m_ending = false;
    std::thread m_thread;
};

// What the reader has said of each site's notifications, as the profile
// keeps it: a line a site, `allowed <origin>` or `blocked <origin>`.
std::map<std::string, bool> parse_notification_sites(std::string const& text)
{
    std::map<std::string, bool> sites;
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::size_t const gap = line.find(' ');
        if (gap == std::string::npos || gap + 1 >= line.size())
            continue;
        std::string const word = line.substr(0, gap);
        if (word == "allowed" || word == "blocked")
            sites[line.substr(gap + 1)] = word == "allowed";
    }
    return sites;
}

std::string serialize_notification_sites(std::map<std::string, bool> const& sites)
{
    std::string text;
    for (auto const& [site, allowed] : sites)
        text += (allowed ? "allowed " : "blocked ") + site + "\n";
    return text;
}

// The containers a fresh profile gets.
constexpr char const* default_containers = "{\"next\": 5, \"containers\": [\n"
                                           "  {\"id\": 1, \"name\": \"Personal\", \"color\": \"#3b82f6\", \"icon\": \"fingerprint\"},\n"
                                           "  {\"id\": 2, \"name\": \"Work\", \"color\": \"#f59e0b\", \"icon\": \"briefcase\"},\n"
                                           "  {\"id\": 3, \"name\": \"Banking\", \"color\": \"#22c55e\", \"icon\": \"dollar\"},\n"
                                           "  {\"id\": 4, \"name\": \"Shopping\", \"color\": \"#ec4899\", \"icon\": \"cart\"}\n"
                                           "]}\n";

std::vector<ui::Browser::Container> load_containers(std::filesystem::path const& path, std::uint32_t& next)
{
    if (std::optional<std::string> const text = read_text_file(path))
        return ui::Browser::containers_from_json(*text, &next);
    write_text_file_atomically(path, default_containers);
    return ui::Browser::containers_from_json(default_containers, &next);
}

// A container's cookie file in the profile: cookies.txt for the default,
// cookies-<name>.txt for the rest, the name held to letters, digits,
// dashes and underscores.
std::filesystem::path cookie_file(std::filesystem::path const& profile, std::string_view container)
{
    if (container.empty())
        return profile / "cookies.txt";
    std::string safe;
    for (char const c : container)
        safe += is_ascii_alphanumeric(static_cast<unsigned char>(c)) || c == '-' || c == '_' ? c : '_';
    return profile / ("cookies-" + safe + ".txt");
}

std::int64_t unix_seconds_now()
{
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

// Where the window saves downloads unless it is told otherwise: the folder
// the system names for them (platform/UserFolders.h). The window makes the
// folder when it is not there yet, so a fresh home folder can still be
// downloaded to.
std::string default_downloads_directory()
{
    return platform::downloads_folder();
}

// themes/default.json beside the executable, or beside its parent directory
// (a build tree inside the repository), else the built-in defaults.
// A file that ships beside the executable or one directory up (a build
// tree's parent is the repository): themes/default.json, assets/icon.png.
std::string shipped_file_path(char const* program, std::filesystem::path const& relative)
{
    std::error_code error;
    std::filesystem::path const exe = std::filesystem::absolute(program, error);
    if (error)
        return {};
    std::filesystem::path const dir = exe.parent_path();
    for (std::filesystem::path const& base : { dir, dir.parent_path() }) {
        std::filesystem::path const candidate = base / relative;
        if (std::filesystem::exists(candidate, error))
            return candidate.string();
    }
    return {};
}

std::string default_theme_path(char const* program)
{
    return shipped_file_path(program, std::filesystem::path("themes") / "default.json");
}

// The window's icon, for the OSes that take one from the client.
std::optional<Bitmap> load_window_icon(char const* program)
{
    std::string const path = shipped_file_path(program, std::filesystem::path("assets") / "icon.png");
    if (path.empty())
        return std::nullopt;
    std::ifstream file(path, std::ios::binary);
    std::vector<std::uint8_t> const bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return decode_png(bytes);
}

// The themes the palette offers: every .json beside the theme file that
// parses as one, by the name it gives itself, in name order.
std::vector<ui::Browser::ThemePreset> theme_presets_beside(std::string const& theme_path)
{
    std::vector<ui::Browser::ThemePreset> presets;
    if (theme_path.empty())
        return presets;
    std::error_code error;
    std::filesystem::path const directory = std::filesystem::path(theme_path).parent_path();
    for (std::filesystem::directory_entry const& entry : std::filesystem::directory_iterator(directory, error)) {
        if (!entry.is_regular_file(error) || entry.path().extension() != ".json")
            continue;
        std::vector<std::string> problems;
        std::optional<ui::Theme> const theme = ui::Theme::load(entry.path().string(), &problems);
        if (!theme || !problems.empty() || theme->name.empty())
            continue;
        presets.push_back({ theme->name, entry.path().string() });
    }
    std::sort(presets.begin(), presets.end(),
        [](ui::Browser::ThemePreset const& a, ui::Browser::ThemePreset const& b) { return a.name < b.name; });
    return presets;
}

// The reader's own themes: a folder in the profile. A theme file of ours
// put there is offered beside the shipped ones; a Firefox or a Chrome theme
// put there — its folder, its .xpi, its .crx — is converted into one, in
// `converted/` under it, and offered the same way.
std::string user_themes_directory(std::string const& profile)
{
    return profile.empty() ? std::string() : (std::filesystem::path(profile) / "themes").string();
}

// Converts what has been put in the folder and has no conversion as new as
// itself, and says what it did. Whether anything was converted.
bool convert_dropped_themes(std::string const& directory)
{
    if (directory.empty())
        return false;
    std::error_code error;
    std::filesystem::path const folder(directory);
    std::filesystem::path const converted = folder / "converted";
    bool any = false;
    for (std::filesystem::directory_entry const& entry : std::filesystem::directory_iterator(folder, error)) {
        if (entry.path() == converted || !ui::is_browser_theme_path(entry.path().string()))
            continue;
        // Done before, and the source not touched since: the stamp beside
        // the conversions holds the source's time.
        std::filesystem::path const stamp = converted / (entry.path().filename().string() + ".stamp");
        std::filesystem::file_time_type const changed = std::filesystem::last_write_time(entry.path(), error);
        std::optional<std::string> const stamped = read_text_file(stamp);
        // As sixty-four bits: one standard library counts a file's time in
        // a hundred and twenty-eight, which to_string has no one answer for.
        std::string const now = std::to_string(static_cast<long long>(changed.time_since_epoch().count()));
        if (stamped && *stamped == now)
            continue;
        std::vector<std::string> problems;
        std::optional<ui::ImportedTheme> const theme = ui::import_browser_theme_from(entry.path().string(), &problems);
        std::optional<std::string> const written
            = theme ? ui::write_imported_theme(*theme, converted.string(), &problems) : std::nullopt;
        for (std::string const& problem : problems)
            std::cerr << problem << "\n";
        if (written) {
            std::cerr << "theme: " << entry.path().filename().string() << " converted: " << *written << "\n";
            any = true;
        }
        // Stamped either way: what cannot be converted is not tried again
        // every time the folder is looked at.
        std::filesystem::create_directories(converted, error);
        write_text_file_atomically(stamp, now);
    }
    return any;
}

// The themes offered: the shipped ones, and the reader's own — the theme
// files in their folder and the conversions under it.
std::vector<ui::Browser::ThemePreset> all_theme_presets(std::string const& theme_path, std::string const& user_directory)
{
    std::vector<ui::Browser::ThemePreset> presets = theme_presets_beside(theme_path);
    auto const offer = [&](std::filesystem::path const& file) {
        std::vector<std::string> problems;
        std::optional<ui::Theme> const theme = ui::Theme::load(file.string(), &problems);
        if (!theme || !problems.empty() || theme->name.empty())
            return;
        for (ui::Browser::ThemePreset const& preset : presets) {
            if (preset.name == theme->name)
                return; // the first of a name stands
        }
        presets.push_back({ theme->name, file.string() });
    };
    if (!user_directory.empty()) {
        std::error_code error;
        std::filesystem::path const folder(user_directory);
        for (std::filesystem::directory_entry const& entry : std::filesystem::directory_iterator(folder, error)) {
            if (entry.is_regular_file(error) && entry.path().extension() == ".json")
                offer(entry.path());
        }
        for (std::filesystem::directory_entry const& entry :
            std::filesystem::directory_iterator(folder / "converted", error)) {
            if (entry.is_directory(error))
                offer(entry.path() / "theme.json");
        }
    }
    std::sort(presets.begin(), presets.end(),
        [](ui::Browser::ThemePreset const& a, ui::Browser::ThemePreset const& b) { return a.name < b.name; });
    return presets;
}

// --import-theme: a Firefox or Chrome theme converted into `directory`, the
// theme file's path on stdout and what could not be carried over on stderr.
int import_theme(std::string const& path, std::string const& directory)
{
    std::vector<std::string> problems;
    std::optional<ui::ImportedTheme> const theme = ui::import_browser_theme_from(path, &problems);
    std::optional<std::string> const written
        = theme && !directory.empty() ? ui::write_imported_theme(*theme, directory, &problems) : std::nullopt;
    for (std::string const& problem : problems)
        std::cerr << problem << "\n";
    if (!written) {
        std::cerr << "error: no theme was converted\n";
        return 1;
    }
    for (std::string const& note : theme->notes)
        std::cerr << "not carried over: " << note << "\n";
    std::cout << *written << "\n";
    return 0;
}

ui::Theme load_theme(std::string const& path)
{
    if (path.empty())
        return ui::Theme {};
    std::vector<std::string> problems;
    std::optional<ui::Theme> const theme = ui::Theme::load(path, &problems);
    for (std::string const& problem : problems)
        std::cerr << problem << "\n";
    return theme.value_or(ui::Theme {});
}

// What kept a theme's pictures from being put on: a file that is not there
// or is no picture is left out, the theme stands, and this says which.
void report_theme_pictures(ui::Browser const& browser)
{
    for (std::string const& problem : browser.theme_problems())
        std::cerr << problem << "\n";
}

// The blocklists folder: `--blocklists`, else blocklists/ beside the
// executable or its parent (the repository's, which ships no lists).
std::string default_blocklists_path(char const* program)
{
    return shipped_file_path(program, std::filesystem::path("blocklists"));
}

net::Blocklists load_blocklists(std::string const& path)
{
    net::Blocklists lists;
    if (path.empty())
        return lists;
    std::vector<std::string> problems;
    lists.load_directory(path, &problems);
    for (std::string const& problem : problems)
        std::cerr << problem << "\n";
    return lists;
}

// The processor time the calling thread has used since it began, in
// milliseconds: for --timings, what the window's own thread cost. Zero
// where the system has no clock for it.
double thread_cpu_ms()
{
#if defined(__linux__) || defined(__APPLE__)
    timespec used {};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &used) == 0)
        return static_cast<double>(used.tv_sec) * 1000.0 + static_cast<double>(used.tv_nsec) / 1e6;
#endif
    return 0;
}

// What drew the window's frames from layers, for --timings: null when the
// window presented pictures.
std::string layers_json(std::optional<platform::Window::LayersAccount> const& account)
{
    if (!account)
        return "null";
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << "{ \"device\": " << json_string(account->device) << ", \"frames\": " << account->frames
        << ", \"uploads\": " << account->uploads << ", \"uploaded_bytes\": " << account->uploaded_bytes << ", \"texture_bytes\": "
        << account->texture_bytes << ", \"drawn_there\": " << account->drawn_there << ", \"shared_frames\": " << account->shared_frames << ", \"render_ms\": " << account->render_ms << " }";
    return out.str();
}

// SASHFOLD_LAYERS=1 with SASHFOLD_ENGINES said: a script's one run has its
// frame from the shell's plan of layers.
bool layered_asked()
{
    char const* const asked = std::getenv("SASHFOLD_LAYERS");
    return asked && *asked && *asked != '0';
}

int run_script_mode(std::string const& script, bool update_goldens, int width, int height,
    std::string const& theme_path, std::string const& blocklists_path, std::string const& downloads)
{
    auto const run = [&](bool in_engines, bool update, bool layered = false) {
        ui::ShellLoader loader;
        loader.set_blocklists(load_blocklists(blocklists_path));
        ui::Browser browser(loader, load_theme(theme_path), width, height);
        loader.set_extensions(browser.extension_store());
        if (proxy_asked)
            browser.set_proxy_override(proxy_asked);
        browser.set_layered(layered);
        // SASHFOLD_SCRIPT_THREADS=1 gives each page's engine a thread of its
        // own, as the window does: an instrument for looking at what only
        // happens across threads. A script's steps then wait on real time
        // (ui/Script.cpp), so its answers are not the same to the byte.
        if (char const* const asked = std::getenv("SASHFOLD_SCRIPT_THREADS"); in_engines && asked && *asked == '1')
            browser.set_page_threads([] {});
        browser.set_pages_in_engines(in_engines);
        report_theme_pictures(browser);
        platform::use_process_clipboard(true); // a script never touches the real clipboard
        platform::write_clipboard_text({}); // and begins with nothing on it
        browser.set_downloads_directory(downloads);
        browser.set_js_heap_limit(js_heap_limit);
        // The four containers a fresh profile gets, so a script can open tabs
        // in them and step through them the way the window does.
        browser.set_containers(ui::Browser::containers_from_json(default_containers));
        browser.set_theme_presets(theme_presets_beside(theme_path));
        browser.set_theme_files(theme_path, theme_path);
        browser.set_filter_lists(loader.blocklists().summary(), blocklists_path);
        return ui::run_script(browser, script, update, std::cout).ok();
    };
    if (engines != Engines::Unsaid)
        return run(engines == Engines::On, update_goldens, layered_asked()) ? 0 : 1;
    // Whole first, which is what writes a golden that is being blessed; then
    // with the pages in engines, which must match what the first left.
    if (!run(false, update_goldens))
        return 1;
    std::cout << "again, each tab's page in an engine of its own:\n";
    if (!run(true, false))
        return 1;
    // And as a window that draws layers has it: the frame put together from
    // the shell's plan by a compositor that keeps its pictures.
    std::cout << "again, the frame as layers:\n";
    return run(true, false, true) ? 0 : 1;
}

// A headless run of the window — under a compositor with no screen — ends
// itself after `exit_after_ms` and, with `timings_path`, writes what the
// real window measured: when the start page was first presented, when
// nothing was left to load, what every present cost, the shell's counters
// and the loader's account, in --bench's terms so the two compare.
int run_window(std::string const& start_url, std::string const& theme_path,
    std::string const& blocklists_path, std::string const& downloads, std::string const& profile,
    char const* program, int exit_after_ms, std::string const& timings_path, std::string const& frames_dir, double frame_every_ms,
    int width, int height)
{
    std::optional<Bitmap> const icon = load_window_icon(program);
    // The window opens as the last run left it — its size, whether it was
    // maximized, and its place where the system lets it choose one — as
    // the profile's window.json says; a size on the command line is the
    // size asked for.
    std::filesystem::path const profile_path = profile.empty() ? std::filesystem::path() : std::filesystem::path(profile);
    // What the reader has set (ui/Settings.h), as the profile's
    // settings.json holds it: read here for what must be known before there
    // is a window or a browser — which theme, and whether the graphics card
    // draws — and handed to the browser whole further down.
    ui::Settings initial_settings;
    if (!profile_path.empty()) {
        if (std::optional<std::string> const text = read_text_file(profile_path / "settings.json")) {
            if (std::optional<ui::Settings> const read = ui::parse_settings(*text))
                initial_settings = *read;
        }
    }
    // The switch for a graphics driver that draws badly: said to the window
    // as SASHFOLD_GPU=0 says it, unless the environment has its own word.
    if (!initial_settings.graphics_card && std::getenv("SASHFOLD_GPU") == nullptr) {
#ifdef _WIN32
        _putenv_s("SASHFOLD_GPU", "0");
#else
        setenv("SASHFOLD_GPU", "0", 1);
#endif
    }
    platform::WindowPlacement placement;
    if (!profile_path.empty()) {
        if (std::optional<std::string> const text = read_text_file(profile_path / "window.json")) {
            if (std::optional<platform::WindowPlacement> const kept = platform::placement_from_json(*text))
                placement = *kept;
        }
    }
    if (width > 0 || height > 0) {
        placement = {};
        placement.width = width > 0 ? width : placement.width;
        placement.height = height > 0 ? height : placement.height;
    }
    std::unique_ptr<platform::Window> window = platform::Window::create("Sashfold", placement, icon ? &*icon : nullptr);
    if (!window) {
        std::cerr << "error: could not open a window (the AppKit shell is not written; on Linux the\n"
                     "       Wayland display must be reachable); --render, --fetch, and --script work everywhere\n";
        return 1;
    }
    ui::ShellLoader loader;
    loader.set_blocklists(load_blocklists(blocklists_path));
    // The theme: the file the reader last chose from the palette, kept in
    // the profile's settings.json, else the shipped one; the palette's
    // presets are the files beside the shipped one either way.
    // A profile that never chose one names none, and follows the shipped
    // theme wherever a later version keeps it.
    std::error_code error;
    std::string theme_file = theme_path;
    if (!initial_settings.theme.empty() && std::filesystem::is_regular_file(initial_settings.theme, error))
        theme_file = initial_settings.theme;
    net::set_global_privacy_control(initial_settings.global_privacy_control);
    loader.set_filtering(initial_settings.content_blocking);
    // What runs beside the window's thread says when it has something for
    // it: a fetch that has its answer, a worker with a word for its page. The
    // window and the loader outlive the threads; the browser does not.
    platform::Window* const waker = window.get();
    bindings::WorkerThreads worker_threads;
    ui::Browser browser(loader, load_theme(theme_file), window->width(), window->height());
    loader.set_extensions(browser.extension_store());
    browser.set_theme_files(theme_path, theme_file);
    browser.set_profile_folder(profile);
    browser.set_filter_lists(loader.blocklists().summary(), blocklists_path);
    browser.set_updates_available(update_check_wanted);
    // The proxy: what the environment names is the system's, which the
    // reader's settings follow unless they say otherwise; one the program
    // was started with stands in place of them.
    browser.set_system_proxy(net::proxy_config_from_environment([](std::string_view name) -> std::optional<std::string> {
        char const* const value = std::getenv(std::string(name).c_str());
        return value ? std::optional<std::string>(value) : std::nullopt;
    }));
    if (proxy_asked)
        browser.set_proxy_override(proxy_asked);
    if (engines != Engines::Off) {
        // Each tab's page in an engine on a thread of its own: this thread
        // keeps the chrome, hands the pages what the reader does, and is
        // woken when one of them has something to show or to say. A page's
        // videos are shown by a compositor on a third thread, so that their
        // pictures do not wait for the page's scripts;
        // SASHFOLD_VIDEO_LAYERS=0 leaves them to the page's own painting,
        // to compare the two.
        if (char const* const asked = std::getenv("SASHFOLD_VIDEO_LAYERS"); asked && *asked == '0')
            browser.set_video_layers(false);
        // Said before the pages' engines are made: each then paints what
        // lies over its page apart from the page's bands.
        browser.set_layered(window->presents_layers());
        browser.set_page_threads([waker] { waker->wake(); });
        browser.set_pages_in_engines(true);
    }
    // A fetch's answer and a worker's word are for a page: its thread's to
    // take up, where it has one, and this one's where it has not.
    std::function<void()> const wake_pages = browser.page_waker();
    loader.set_on_fetch_done([waker, wake_pages] {
        wake_pages();
        waker->wake();
    });
    worker_threads.set_wake([waker, wake_pages] {
        wake_pages();
        waker->wake();
    });
    // The desktop's assistive technology: the system's bridge, reached on
    // a thread of its own, which wakes the window and the pages when a tool
    // asks something of them. Gone before the browser, and out of the
    // pages' reach before it goes.
    ui::WindowAccessibility accessibility;
    accessibility.open("Sashfold", [waker, wake_pages] {
        wake_pages();
        waker->wake();
    });
    // The desktop's notifications, for the pages of sites the reader
    // allows: reached in the background, and gone before the browser is.
    std::unique_ptr<platform::Notifier> const notifier = platform::open_notifier("Sashfold", [waker] { waker->wake(); });
    browser.set_notifier(notifier.get());
    // The machine's cameras and microphones, for the pages of sites the
    // reader allows. Nothing is opened, or looked for, before a page asks.
    browser.set_capture_devices(ui::make_capture_hub(), true);
    // The security keys plugged into the machine, for the pages' Web
    // Authentication: found and spoken to on the requests' own threads.
    browser.set_security_key_transport(auth::system_transport(), [waker] { waker->wake(); });
    // A notice pressed brings the window forward with the desktop's leave.
    browser.set_on_raise_window([&window](std::string const& token) { window->activate(token); });
    // A page's drag that leaves the window is handed to the desktop.
    browser.set_drag_out([&window](platform::Window::DragOut const& drag) { return window->start_drag(drag); });
    // Spelling, in the reader's language: the system's Hunspell dictionaries
    // first, then the one shipped beside the program; read in the background.
    {
        std::string language;
        for (char const* name : { "LC_ALL", "LC_MESSAGES", "LANG" }) {
            if (char const* const value = std::getenv(name); value && *value && std::string_view(value) != "C" && std::string_view(value) != "POSIX") {
                language = value;
                break;
            }
        }
        // Pages are asked for the same language, with English after it,
        // until the reader's settings name their own.
        browser.set_system_languages(net::languages_for_locale(language));
        language = language.substr(0, language.find_first_of(".@"));
        if (language.empty())
            language = "en_US";
        std::vector<std::string> folders = text::system_dictionary_folders();
        if (!profile.empty())
            folders.push_back((std::filesystem::path(profile) / "dictionaries").string());
        if (std::string const shipped = shipped_file_path(program, "dictionaries"); !shipped.empty())
            folders.push_back(shipped);
        std::string const own_words = profile.empty() ? std::string() : (std::filesystem::path(profile) / "spelling-words.txt").string();
        std::string const settings = profile.empty() ? std::string() : (std::filesystem::path(profile) / "spelling-settings.txt").string();
        auto spell = std::make_shared<ui::SpellService>(language, std::move(folders), own_words, settings);
        browser.set_spell_service(std::move(spell));
    }
    // The desktop's file chooser, for file inputs: opened on a thread of its
    // own, which wakes the loop when it has answered.
    browser.set_file_chooser([waker](platform::FileChoice choice) { return platform::open_file_chooser(std::move(choice), [waker] { waker->wake(); }); });
    // A download the reader asks to open, or to see in its folder, is the
    // desktop's to open: asked on a thread of its own, which wakes the
    // window with the answer — if the window is still there by then.
    struct DesktopWaker {
        std::mutex mutex;
        platform::Window* window = nullptr;
    };
    std::shared_ptr<DesktopWaker> const desktop_waker = std::make_shared<DesktopWaker>();
    desktop_waker->window = waker;
    struct DesktopWakerLet {
        std::shared_ptr<DesktopWaker> held;
        ~DesktopWakerLet()
        {
            std::lock_guard<std::mutex> const lock(held->mutex);
            held->window = nullptr;
        }
    } const desktop_waker_let { desktop_waker };
    // A download that has begun, moved on or ended wakes the window too.
    browser.set_downloads_wake([desktop_waker] {
        std::lock_guard<std::mutex> const lock(desktop_waker->mutex);
        if (desktop_waker->window)
            desktop_waker->window->wake();
    });
    browser.set_file_opener([desktop_waker](std::string const& path, platform::OpenAs how, std::function<void(bool taken)> done) {
        platform::open_with_desktop(path, how, [desktop_waker, done = std::move(done)](bool taken) {
            if (done)
                done(taken);
            std::lock_guard<std::mutex> const lock(desktop_waker->mutex);
            if (desktop_waker->window)
                desktop_waker->window->wake();
        });
    });
    // Whether the desktop is dark, and whether it asks for less motion:
    // found in the background and followed while the window is open. Pages
    // whose colors and motion the reader leaves to the system go by it.
    std::shared_ptr<std::atomic<bool>> const appearance_moved = std::make_shared<std::atomic<bool>>(false);
    platform::start_appearance_lookup([desktop_waker, appearance_moved] {
        appearance_moved->store(true);
        std::lock_guard<std::mutex> const lock(desktop_waker->mutex);
        if (desktop_waker->window)
            desktop_waker->window->wake();
    });
    // The PDF viewer's print button: the system's print dialog, on a thread of its own.
    ui::set_pdf_printer([waker](platform::PrintJob job) { return platform::print_document(std::move(job), [waker] { waker->wake(); }); });
    struct PrinterLet {
        ~PrinterLet() { ui::set_pdf_printer(nullptr); }
    } const printer_let;
    struct NotifierLet {
        ui::Browser& browser;
        ~NotifierLet() { browser.set_notifier(nullptr); }
    } const notifier_let { browser };
    // Carets blink as the desktop has them (its setting found in the
    // background; the defaults until then).
    platform::start_caret_blink_lookup();
    platform::allow_following_presence(); // once an extension asks whether anyone is here
    browser.set_caret_blinks(true);
    report_theme_pictures(browser);
    browser.set_scale(window->scale());
    browser.set_downloads_directory(downloads);
    browser.set_js_heap_limit(js_heap_limit);
    browser.set_worker_threads(&worker_threads);
    // The reader's own themes join the shipped ones: what is in the
    // profile's themes folder, a Firefox or Chrome theme dropped there
    // converted first.
    std::string const user_themes = user_themes_directory(profile);
    if (!user_themes.empty())
        std::filesystem::create_directories(user_themes, error);
    convert_dropped_themes(user_themes);
    browser.set_theme_presets(all_theme_presets(theme_path, user_themes));
    browser.set_user_themes_directory(user_themes); // a theme downloaded is converted here and put on at once
    // Sashfold's own wallpapers for the new-tab page: the folder that
    // ships beside the themes.
    browser.set_wallpapers_directory(shipped_file_path(program, "wallpapers"));
    browser.set_weather_directory(shipped_file_path(program, "weather"));
    browser.set_extensions_directory((std::filesystem::path(profile) / "extensions").string());
    // The cache lives in the profile too: what was fetched last time is
    // there, and a page that has not changed costs a conditional request.
    if (!profile_path.empty())
        loader.cache().set_directory((profile_path / "cache").string());
    // The certificate revocation lists beside it, so a start does not fetch
    // every CA's list again inside its first handshakes.
    if (!profile_path.empty())
        platform::set_revocation_directory((profile_path / "cache" / "revocation").string());
    // And the pages' IndexedDB databases, each written as it commits.
    if (!profile_path.empty())
        browser.set_storage_directory((profile_path / "storage").string());

    // The profile: the containers offered, the cookie jars (the default's
    // and one per container), every page's localStorage, and the session
    // — the tabs of the last run come back, each page fetched when its tab
    // is shown, and a URL on the command line opens beside them. Each
    // file is written back whenever what it holds changes — at most once
    // a second, and once more at the end — whole or not at all, so a
    // crash loses a second of it at most.
    std::string saved_session;
    std::string saved_placement = platform::placement_json(placement);
    std::uint64_t saved_storage = 0;
    std::uint64_t saved_bookmarks = 0;
    std::map<std::string, std::uint64_t> saved_files; // the shell's other files, by name (Browser::profile_files)
    std::map<std::string, std::uint64_t> saved_cookies; // by container name; "" the default
    std::uint64_t saved_transport_security = 0;
    std::string saved_notification_sites;
    std::uint64_t saved_containers = 0;
    // The update check: what the profile remembers of it, whether that has
    // changed since it was written, and the question on its way. Only a
    // browser with a profile asks: without one there is nowhere to keep
    // when it last did.
    bool update_checks = update_check_wanted && !profile_path.empty() && initial_settings.check_for_updates;
    ui::UpdateState update_state;
    bool update_state_changed = false;
    // A build that replaces itself fetches the newer release it is told of
    // and keeps it, checked, for its next start: once a run for a version,
    // whatever came of it.
    std::string const release_waits_in = ui::staging_folder(profile);
    std::shared_ptr<net::FetchTicket> release_ticket;
    std::string release_asked_for;
    std::string release_waiting;
    std::shared_ptr<net::FetchTicket> update_ticket;
    std::shared_ptr<net::FetchTicket> weather_ticket;
    // A version that failed its first start here is not offered again.
    std::vector<std::string> const refused_releases = ui::refused_releases(profile);
    auto const newer_release = [&update_state, &refused_releases] {
        bool const refused = std::ranges::find(refused_releases, update_state.latest) != refused_releases.end();
        return !refused && ui::is_newer_release(update_state.latest, SASHFOLD_VERSION) ? update_state.latest : std::string();
    };
    bool restored = false;
    if (!profile_path.empty()) {
        std::uint32_t next_container = 0;
        std::vector<ui::Browser::Container> kept_containers = load_containers(profile_path / "containers.json", next_container);
        browser.set_containers(std::move(kept_containers), next_container);
        std::int64_t const now = unix_seconds_now();
        std::vector<std::string> names { "" };
        for (ui::Browser::Container const& container : browser.containers())
            names.push_back(container.name);
        for (std::string const& name : names) {
            if (std::optional<std::string> const text = read_text_file(cookie_file(profile_path, name)))
                loader.cookies(name).load(*text, now);
            saved_cookies[name] = loader.cookies(name).changes();
        }
        // The hosts that asked for HTTPS only (net/Hsts.h), one list for
        // the profile.
        if (std::optional<std::string> const text = read_text_file(profile_path / "hsts.txt"))
            loader.transport_security().load(*text, now);
        saved_transport_security = loader.transport_security().changes();
        // What the reader has said of each site's notifications.
        if (std::optional<std::string> const text = read_text_file(profile_path / "notifications.txt")) {
            browser.set_notification_sites(parse_notification_sites(*text));
            saved_notification_sites = serialize_notification_sites(browser.notification_sites());
        }
        // A new profile's day starts now: its first run asks no server the
        // reader did not name.
        if (std::optional<std::string> const text = read_text_file(profile_path / "update.txt"))
            update_state = ui::parse_update_state(*text);
        if (update_state.checked == 0) {
            update_state.checked = now;
            update_state_changed = true;
        }
        browser.set_update_notice(update_checks ? newer_release() : std::string(), update_checks, false, replaces_itself);
        if (std::optional<std::string> const text = read_text_file(profile_path / "storage.json"))
            browser.restore_storage(*text);
        saved_storage = browser.storage_changes();
        // The reader's bookmarks. A file that cannot be read as one is left
        // alone — nothing is written over it until a bookmark changes.
        std::filesystem::path const bookmark_backups = profile_path / "bookmark-backups";
        if (std::optional<std::string> const text = read_text_file(profile_path / "bookmarks.json")) {
            if (!browser.restore_bookmarks(*text)) {
                std::cerr << "sashfold: bookmarks.json is not a bookmarks file; it is left as it is\n";
            } else if (std::optional<ui::Bookmarks> const held = ui::Bookmarks::from_json(*text); held && held->count() > 0) {
                // A dated copy of them as the day's first start found them,
                // the last ten days' kept: what the bookmarks page puts back.
                std::time_t const now_time = std::time(nullptr);
                std::tm local {};
#ifdef _WIN32
                localtime_s(&local, &now_time);
#else
                localtime_r(&now_time, &local);
#endif
                char today[16];
                std::snprintf(today, sizeof today, "%04d-%02d-%02d", (local.tm_year + 1900) % 10000, (local.tm_mon + 1) % 100, local.tm_mday % 100);
                ui::keep_bookmark_backup(bookmark_backups.string(), *text, today, held->backups_kept());
            }
        }
        saved_bookmarks = browser.bookmarks_changes();
        browser.set_bookmark_backups_directory(bookmark_backups.string());
        // The shell's other files: each read back, and one that cannot be
        // read as what it is left alone until what it holds changes.
        for (std::string const& name : ui::Browser::profile_files()) {
            if (std::optional<std::string> const text = read_text_file(profile_path / name)) {
                if (!browser.restore_profile_file(name, *text))
                    std::cerr << "sashfold: " << name << " is not what the profile keeps under that name; it is left as it is\n";
            }
            saved_files[name] = browser.profile_file_changes(name);
        }
#ifdef _WIN32
        char const* const home = std::getenv("USERPROFILE");
#else
        char const* const home = std::getenv("HOME");
#endif
        // Where other browsers keep their bookmarks: looked at only when the
        // reader opens the bookmarks page's import view, and only read.
        if (home && *home)
            browser.set_bookmark_sources_home(home);
        // A run that was ended without closing left what it was to forget
        // as it closed: it goes now. (After a clean close there is none.)
        browser.clear_for_close();
        // What a start opens is the reader's to say: the tabs the last run
        // ended with, unless they have it open the home page or a new tab.
        if (initial_settings.startup == ui::Settings::Startup::Restore) {
            if (std::optional<std::string> const text = read_text_file(profile_path / "session.json")) {
                restored = browser.restore_session(*text);
                if (restored)
                    saved_session = browser.session_json();
            }
        }
    }
    if (!restored) {
        std::string first = "about:sashfold";
        bool const at_home = initial_settings.startup == ui::Settings::Startup::Home && !initial_settings.home_page.empty();
        if (initial_settings.startup != ui::Settings::Startup::Restore && !at_home)
            first = "about:newtab";
        // The home page, or each of them in a tab of its own, the first in front.
        if (start_url.empty() && at_home)
            browser.go_home();
        else
            browser.navigate(start_url.empty() ? first : start_url);
    } else if (!start_url.empty()) {
        browser.new_tab();
        browser.navigate(start_url);
    }
    // The timings: the clock starts with that navigation; every present is
    // clocked; the first present of the page and the moment nothing was
    // left to load are kept.
    using clock = std::chrono::steady_clock;
    using wall_ms = std::chrono::duration<double, std::milli>;
    auto const started = clock::now();
    double first_present_ms = 0;
    std::string update_trial = update_trial_to_end();
    double loaded_ms = 0;
    std::vector<double> present_ms;
    ui::Profile const base_profile = browser.profile();
    // With --frames-to, what the reader would have seen, as it was shown:
    // the frame presented as each --frame-every of real time passes, and
    // the last one at the end — the real window, on the real clock.
    double next_capture_ms = frame_every_ms;
    Bitmap const* last_presented = nullptr;
    // A driven window with a `gaps` step counts what its pages write that
    // the engine drops, as --render --gaps does, from the start: the census
    // of a page only a real window gets to.
    GapCensus window_gaps;
    struct GapSinkReset {
        ~GapSinkReset() { css::set_gap_sink(nullptr); }
    } const gap_sink_reset;
    if (std::any_of(drive_steps.begin(), drive_steps.end(), [](DriveStep const& step) { return step.command == "gaps"; }))
        css::set_gap_sink([&window_gaps](std::string_view kind, std::string_view item) { window_gaps.note(kind, item); });
    auto const capture = [&](Bitmap const& frame, std::string const& name) {
        std::ofstream out(std::filesystem::path(frames_dir) / name, std::ios::binary);
        std::vector<std::uint8_t> const png = encode_png(frame);
        out.write(reinterpret_cast<char const*>(png.data()), static_cast<std::streamsize>(png.size()));
    };
    auto const present = [&](Bitmap const& frame) {
        auto const t = clock::now();
        if (std::optional<Rect> const changed = browser.take_frame_change())
            window->present_changed(frame, *changed);
        else
            window->present(frame);
        present_ms.push_back(wall_ms(clock::now() - t).count());
        last_presented = &frame;
        double const at = wall_ms(t - started).count();
        if (!frames_dir.empty() && at >= next_capture_ms) {
            char name[32];
            std::snprintf(name, sizeof name, "frame-%06.0f.png", at);
            capture(frame, name);
            while (next_capture_ms <= at)
                next_capture_ms += frame_every_ms;
        }
    };
    // A window that draws layers on the GPU is handed the frame as the
    // shell's plan of them and not as a picture; a frame that is kept is
    // then read back from the GPU — what the reader was shown. A GPU that
    // will not draw leaves the window presenting pictures as before.
    bool presented_layers = false;
    Bitmap read_back(1, 1);
    auto const capture_shown = [&](std::string const& name) {
        if (presented_layers) {
            if (window->read_presented(read_back))
                capture(read_back, name);
        } else if (last_presented != nullptr) {
            capture(*last_presented, name);
        }
    };
    auto const show = [&] {
        if (window->presents_layers()) {
            gpu::FramePlan const& plan = browser.frame_plan();
            auto const t = clock::now();
            if (window->present_layers(plan)) {
                present_ms.push_back(wall_ms(clock::now() - t).count());
                presented_layers = true;
                double const at = wall_ms(t - started).count();
                if (!frames_dir.empty() && at >= next_capture_ms) {
                    char name[32];
                    std::snprintf(name, sizeof name, "frame-%06.0f.png", at);
                    capture_shown(name);
                    while (next_capture_ms <= at)
                        next_capture_ms += frame_every_ms;
                }
                return;
            }
        }
        if (browser.layered())
            browser.set_layered(false);
        presented_layers = false;
        present(browser.frame());
    };
    // Written by a thread of its own, which the end of this function waits
    // for: nothing of the profile is written by the window's thread.
    ProfileWriter writer;
    auto last_profile_write = std::chrono::steady_clock::now();
    // Writes whatever of the profile changed; true when a write is still
    // owed because the last one was less than a second ago.
    auto const save_profile = [&](bool regardless) {
        if (profile_path.empty())
            return false;
        auto const now = std::chrono::steady_clock::now();
        bool const throttled = !regardless && now - last_profile_write < std::chrono::seconds(1);
        bool owed = false;
        if (std::string session = browser.session_json(); session != saved_session) {
            if (throttled) {
                owed = true;
            } else {
                writer.write(profile_path / "session.json", session);
                saved_session = std::move(session);
                last_profile_write = now;
            }
        }
        // Where the window stands: written as a drag of its edge goes on, a
        // second apart, so that a crash keeps the size it was given.
        if (std::optional<platform::WindowPlacement> const now_placed = window->placement()) {
            if (std::string placed = platform::placement_json(*now_placed); placed != saved_placement) {
                if (throttled) {
                    owed = true;
                } else {
                    writer.write(profile_path / "window.json", placed);
                    saved_placement = std::move(placed);
                    last_profile_write = now;
                }
            }
        }
        if (browser.bookmarks_changes() != saved_bookmarks) {
            if (throttled) {
                owed = true;
            } else {
                writer.write(profile_path / "bookmarks.json", browser.bookmarks_json());
                saved_bookmarks = browser.bookmarks_changes();
                last_profile_write = now;
            }
        }
        for (std::string const& name : ui::Browser::profile_files()) {
            std::uint64_t const changes = browser.profile_file_changes(name);
            if (changes == saved_files[name])
                continue;
            if (throttled) {
                owed = true;
            } else {
                if (std::function<std::string()> make = browser.profile_file_maker(name))
                    writer.write(profile_path / name, std::move(make));
                else
                    writer.write(profile_path / name, browser.profile_file(name));
                saved_files[name] = changes;
                last_profile_write = now;
            }
        }
        if (browser.storage_changes() != saved_storage) {
            if (throttled) {
                owed = true;
            } else {
                // The count first: a page on a thread of its own may store
                // more while the areas are being written out, which is then
                // written the next time.
                std::uint64_t const changes = browser.storage_changes();
                writer.write(profile_path / "storage.json", browser.storage_json());
                saved_storage = changes;
                last_profile_write = now;
            }
        }
        std::vector<std::string> names { "" };
        for (std::string const& name : loader.container_names())
            names.push_back(name);
        for (std::string const& name : names) {
            net::CookieJar& jar = loader.cookies(name);
            auto const written = saved_cookies.find(name);
            if (written != saved_cookies.end() && written->second == jar.changes())
                continue;
            if (throttled) {
                owed = true;
            } else {
                std::uint64_t const changes = jar.changes();
                writer.write(cookie_file(profile_path, name), jar.serialize());
                saved_cookies[name] = changes;
                last_profile_write = now;
            }
        }
        if (update_state_changed) {
            if (throttled) {
                owed = true;
            } else {
                writer.write(profile_path / "update.txt", ui::serialize_update_state(update_state));
                update_state_changed = false;
                last_profile_write = now;
            }
        }
        // The containers, when the settings page has changed them; and one
        // taken away takes its cookies with it, in memory and on disk.
        if (std::uint64_t const changes = browser.containers_changes(); changes != saved_containers) {
            saved_containers = changes;
            for (ui::Browser::Container const& container : browser.containers()) {
                if (!saved_cookies.contains(container.name))
                    saved_cookies[container.name] = loader.cookies(container.name).changes();
            }
            std::string const text = ui::Browser::containers_to_json(browser.containers(), browser.containers_next_id());
            writer.write(profile_path / "containers.json", text);
            for (std::string const& gone : browser.take_removed_containers()) {
                loader.cookies(gone).clear_since(0);
                saved_cookies[gone] = loader.cookies(gone).changes(); // empty, and not written out again
                std::filesystem::remove(cookie_file(profile_path, gone), error);
            }
        }
        if (std::string sites = serialize_notification_sites(browser.notification_sites()); sites != saved_notification_sites) {
            if (throttled) {
                owed = true;
            } else {
                writer.write(profile_path / "notifications.txt", sites);
                saved_notification_sites = std::move(sites);
                last_profile_write = now;
            }
        }
        if (net::TransportSecurity& known = loader.transport_security(); known.changes() != saved_transport_security) {
            if (throttled) {
                owed = true;
            } else {
                std::uint64_t const changes = known.changes();
                writer.write(profile_path / "hsts.txt", known.serialize(unix_seconds_now()));
                saved_transport_security = changes;
                last_profile_write = now;
            }
        }
        return owed;
    };

    std::filesystem::file_time_type theme_stamp;
    if (!theme_file.empty())
        theme_stamp = std::filesystem::last_write_time(theme_file, error);
    auto last_theme_check = std::chrono::steady_clock::now();
    auto last_settings_check = std::chrono::steady_clock::now();
    std::filesystem::file_time_type settings_stamp
        = profile_path.empty() ? std::filesystem::file_time_type() : std::filesystem::last_write_time(profile_path / "settings.json", error);
    std::uint64_t settings_acted_on = browser.settings_changes();
    // The themes folder is looked at too: a folder's time moves when
    // something is put in it or taken out.
    std::filesystem::file_time_type themes_stamp;
    if (!user_themes.empty())
        themes_stamp = std::filesystem::last_write_time(user_themes, error);
    auto last_themes_check = std::chrono::steady_clock::now();
    std::string last_title;
    std::optional<Rect> last_caret;
    std::size_t next_drive_step = 0;
    // How long the window's thread was held, turn by turn: what the reader
    // feels as a window that does not answer. Said once at the end.
    std::size_t turns_over_50 = 0;
    std::size_t turns_over_250 = 0;
    double held_ms = 0; // the sum of the turns of 50 ms and more
    double longest_turn_ms = 0;

    bool running = true;
    while (running) {
        if (exit_after_ms > 0 && wall_ms(clock::now() - started).count() >= exit_after_ms) {
            if (!frames_dir.empty())
                capture_shown("frame-last.png");
            break;
        }
        // One turn of the loop, clocked: what it took in, what it cost, and
        // where — said on stderr for a turn the reader could feel, and for
        // every turn that did anything under --trace-frames.
        auto const turn_started = clock::now();
        ui::Profile const turn_profile = browser.profile();
        ui::Browser::EngineAccount const turn_engine = browser.engine_account();
        double const turn_waited = loader.census().total().waited_ms;
        std::size_t turn_events = 0;
        std::size_t turn_resizes = 0;
        // A window being dragged reports dozens of sizes a second; the last
        // of a batch is the one the window has, and the only one acted on.
        std::optional<std::pair<int, int>> resized;
        std::optional<float> rescaled;
        // A pointer reports where it is up to a thousand times a second, and
        // every report asks what is under it — a walk of the page as it is
        // laid out. Everything that has arrived is taken in first, and of
        // each run of moves only the last, which says where the pointer is,
        // is acted on (platform::keep_last_pointer_moves).
        std::vector<platform::WindowEvent> batch;
        for (platform::WindowEvent arrived; window->poll(arrived);)
            batch.push_back(std::move(arrived));
        turn_events = batch.size();
        platform::keep_last_pointer_moves(batch);
        for (platform::WindowEvent const& event : batch) {
            using Kind = platform::WindowEvent::Kind;
            switch (event.kind) {
            case Kind::Close: browser.request_close_window(); break;
            case Kind::Resize:
                resized = std::pair<int, int> { event.width, event.height };
                ++turn_resizes;
                break;
            case Kind::Scale: rescaled = event.scale; break;
            case Kind::MouseMove: browser.mouse_move(event.x, event.y); break;
            case Kind::MouseDown: browser.mouse_down(event.x, event.y, event.button, event.modifiers); break;
            case Kind::MouseUp: browser.mouse_up(event.x, event.y, event.button); break;
            case Kind::Wheel: browser.wheel(event.x, event.y, event.wheel, event.modifiers); break;
            case Kind::Scroll: browser.scroll_pixels(event.x, event.y, event.scroll_x, event.scroll_y); break;
            case Kind::KeyDown: browser.key_down(event.key); break;
            case Kind::Text: browser.text_input(event.text); break;
            case Kind::Preedit: browser.preedit(event.preedit); break;
            case Kind::Commit: browser.commit_text(event.commit); break;
            case Kind::Active: browser.set_window_active(event.active); break;
            case Kind::Visible: browser.set_window_visible(event.visible); break;
            case Kind::DragEnter:
                browser.drag_enter(event.x, event.y, event.drag_formats,
                    [w = window.get()](std::string const& format) { return w->drag_data(format); },
                    [w = window.get()](platform::Window::DragAction action, std::string const& format) { w->answer_drag(action, format); });
                break;
            case Kind::DragMove: browser.drag_move(event.x, event.y); break;
            case Kind::DragLeave:
                browser.drag_leave();
                window->finish_drag(false);
                break;
            case Kind::DragDrop: window->finish_drag(browser.drag_drop(event.x, event.y)); break;
            case Kind::DragOutEnded: browser.drag_out_ended(event.drag_result); break;
            case Kind::None: break;
            }
        }
        if (!running)
            break;
        // A driven window's steps that have come due.
        while (next_drive_step < drive_steps.size()
            && wall_ms(clock::now() - started).count() >= drive_steps[next_drive_step].at_ms) {
            DriveStep const& step = drive_steps[next_drive_step++];
            std::istringstream numbers(step.argument);
            int x = 0;
            int y = 0;
            int notches = 0;
            std::cerr << "drive: " << trace_stamp() << step.command << " " << step.argument;
            ++turn_events;
            if (step.command == "click" && numbers >> x >> y) {
                browser.mouse_move(x, y);
                browser.mouse_down(x, y, 1);
                browser.mouse_up(x, y, 1);
            } else if (step.command == "click-text") {
                if (std::optional<std::pair<int, int>> const at = browser.find_text(step.argument)) {
                    std::cerr << " \xe2\x80\x94 at " << at->first << ", " << at->second;
                    browser.mouse_move(at->first, at->second);
                    browser.mouse_down(at->first, at->second, 1);
                    browser.mouse_up(at->first, at->second, 1);
                } else {
                    std::cerr << " \xe2\x80\x94 no text run contains it";
                }
            } else if (step.command == "move" && numbers >> x >> y) {
                browser.mouse_move(x, y);
            } else if (step.command == "press" && numbers >> x >> y) {
                // A press and its release as steps of their own, with moves
                // between them: a drag, as a hand makes one.
                browser.mouse_move(x, y);
                browser.mouse_down(x, y, 1);
            } else if (step.command == "right-click" && numbers >> x >> y) {
                browser.mouse_move(x, y);
                browser.mouse_down(x, y, 3);
                browser.mouse_up(x, y, 3);
            } else if (step.command == "release" && numbers >> x >> y) {
                browser.mouse_move(x, y);
                browser.mouse_up(x, y, 1);
            } else if (step.command == "dump-dom" || step.command == "dump-layout") {
                // `<ms> dump-dom <file>` / `<ms> dump-layout <file>`: the
                // page's document as its scripts left it, or its fragment
                // tree, written at that moment of the driven run.
                std::string const text = step.command == "dump-dom" ? browser.page_html() : browser.layout_text();
                std::ofstream(step.argument, std::ios::binary) << text;
                std::cerr << " (" << text.size() << " bytes)";
            } else if (step.command == "wheel" && numbers >> x >> y >> notches) {
                browser.mouse_move(x, y);
                browser.wheel(x, y, notches);
            } else if (step.command == "type") {
                // Each character as a keyboard gives it: the key going down,
                // then the text it types.
                for (char32_t const code_point : decode_utf8(step.argument)) {
                    if (code_point > U' ' && code_point < 0x7F) {
                        platform::KeyEvent key;
                        key.key = platform::Key::Letter;
                        key.shift = code_point >= U'A' && code_point <= U'Z';
                        key.letter = code_point >= U'a' && code_point <= U'z' ? code_point - U'a' + U'A' : code_point;
                        browser.key_down(key);
                    } else if (code_point == U' ') {
                        platform::KeyEvent key;
                        key.key = platform::Key::Space;
                        browser.key_down(key);
                    }
                    browser.text_input(code_point);
                }
            } else if (step.command == "key") {
                static constexpr std::pair<char const*, platform::Key> named[] = {
                    { "enter", platform::Key::Enter }, { "escape", platform::Key::Escape },
                    { "tab", platform::Key::Tab }, { "space", platform::Key::Space },
                    { "pagedown", platform::Key::PageDown }, { "pageup", platform::Key::PageUp },
                    { "end", platform::Key::End }, { "home", platform::Key::Home },
                    { "backspace", platform::Key::Backspace }, { "f5", platform::Key::F5 },
                    { "f12", platform::Key::F12 }, { "left", platform::Key::Left }, { "right", platform::Key::Right },
                    { "up", platform::Key::Up }, { "down", platform::Key::Down },
                    { "f10", platform::Key::F10 }, { "menu", platform::Key::Menu },
                };
                // A chord: ctrl+t, ctrl+shift+t, alt+left — the key after the
                // last '+', the ones before it held.
                platform::KeyEvent key;
                std::string rest = step.argument;
                for (std::size_t plus = rest.find('+'); plus != std::string::npos; plus = rest.find('+')) {
                    std::string const held = rest.substr(0, plus);
                    key.ctrl = key.ctrl || held == "ctrl";
                    key.shift = key.shift || held == "shift";
                    key.alt = key.alt || held == "alt";
                    rest = rest.substr(plus + 1);
                }
                for (auto const& [name, named_key] : named) {
                    if (rest == name)
                        key.key = named_key;
                }
                if (rest == "equal" || rest == "minus" || rest == "plus")
                    rest = rest == "equal" ? "=" : rest == "minus" ? "-" : "+";
                if (key.key == platform::Key::None && rest.size() == 1 && rest[0] > ' ' && rest[0] < 0x7F) {
                    // A letter, a digit or a punctuation key, as the window gives them.
                    key.key = platform::Key::Letter;
                    key.letter = static_cast<char32_t>(rest[0] >= 'a' && rest[0] <= 'z' ? rest[0] - 'a' + 'A' : rest[0]);
                }
                if (key.key != platform::Key::None)
                    browser.key_down(key);
                else
                    std::cerr << " \xe2\x80\x94 not a key this knows";
            } else if (step.command == "navigate") {
                browser.navigate(step.argument);
            } else if (step.command == "text" && !frames_dir.empty()) {
                std::ofstream out(std::filesystem::path(frames_dir) / step.argument, std::ios::binary);
                out << "url: " << (browser.current_url() ? browser.current_url()->serialize() : std::string()) << "\n"
                    << "title: " << browser.page_title() << "\n--- text ---\n"
                    << browser.page_text() << "\n--- console ---\n"
                    << browser.console_text();
            } else if (step.command == "gaps" && !frames_dir.empty()) {
                // `<ms> gaps <file>`: the census so far, into the frames folder.
                write_gaps((std::filesystem::path(frames_dir) / step.argument).string(), window_gaps);
            } else if (step.command == "frame" && !frames_dir.empty()) {
                capture_shown(step.argument);
            } else {
                std::cerr << " \xe2\x80\x94 not a step this knows";
            }
            std::cerr << "\n";
        }
        if (rescaled)
            browser.set_scale(*rescaled);
        if (resized)
            browser.resize(resized->first, resized->second);
        auto const events_done = clock::now();
        // The input method follows the caret: told where it is whenever
        // that changes, and that there is none when no field has focus.
        if (std::optional<Rect> const caret = browser.text_input_area(); caret != last_caret) {
            window->set_text_input(caret);
            last_caret = caret;
        }
        // The frame: the shell's where the system draws none, and what the
        // reader asked of it through that frame.
        if (window->wants_client_decorations() != browser.window_controls())
            browser.set_window_controls(window->wants_client_decorations());
        {
            using Request = ui::Browser::WindowRequest;
            using Edge = platform::WindowEdge;
            switch (browser.take_window_request()) {
            case Request::None: break;
            case Request::Move: window->begin_move(); break;
            case Request::Minimize: window->minimize(); break;
            case Request::ToggleMaximize: window->toggle_maximize(); break;
            case Request::Close: running = false; break;
            case Request::ResizeTop: window->begin_resize(Edge::Top); break;
            case Request::ResizeBottom: window->begin_resize(Edge::Bottom); break;
            case Request::ResizeLeft: window->begin_resize(Edge::Left); break;
            case Request::ResizeRight: window->begin_resize(Edge::Right); break;
            case Request::ResizeTopLeft: window->begin_resize(Edge::TopLeft); break;
            case Request::ResizeTopRight: window->begin_resize(Edge::TopRight); break;
            case Request::ResizeBottomLeft: window->begin_resize(Edge::BottomLeft); break;
            case Request::ResizeBottomRight: window->begin_resize(Edge::BottomRight); break;
            case Request::EnterFullscreen: window->set_fullscreen(true); break;
            case Request::ExitFullscreen: window->set_fullscreen(false); break;
            }
            if (!running)
                break;
        }

        // A step of loading that can be done now. A page of the web is
        // fetched on another thread, and while it is on its way there is
        // nothing to do here but what the reader asks.
        bool const loaded = browser.load_ready();
        if (loaded) {
            show(); // the "Loading" frame, before a fetch that is made here
            browser.tick();
        }
        // The shell's own steps, with the pages on threads of their own: a page
        // wakes this loop when it has something to say, and whatever hangs on
        // that — an extension's popup that has its picture now, what the
        // extensions are told of the tabs — has its turn whether or not a page
        // asked for anything.
        bool const stepped = !loaded && browser.page_threads() && browser.tick();
        auto const load_done = clock::now();
        browser.run_scripts(); // the pages' timers that came due
        accessibility.turn(browser, browser.window_active()); // the chrome, while a tool is there
        auto const scripts_done = clock::now();
        std::size_t const presents_before = present_ms.size();
        if (browser.needs_paint())
            show();
        auto const frame_done = clock::now();
        {
            // The turn's account. A turn the reader could feel — a quarter of
            // a second — is always said; every turn that did anything is
            // under --trace-frames. The journal then has what a stall was
            // made of, and nobody has to guess.
            double const total = wall_ms(frame_done - turn_started).count();
            if (total >= 50.0) {
                ++turns_over_50;
                held_ms += total;
            }
            if (total >= 250.0)
                ++turns_over_250;
            longest_turn_ms = std::max(longest_turn_ms, total);
            bool const worked = turn_events > 0 || loaded || present_ms.size() != presents_before;
            if (total >= 250.0 || (trace_frames && worked)) {
                ui::Profile const spent = profile_since(browser.profile(), turn_profile);
                ui::Browser::EngineAccount const engine = engine_since(browser.engine_account(), turn_engine);
                double const presented = present_ms.size() != presents_before ? present_ms.back() : 0.0;
                std::cerr << std::fixed << std::setprecision(1) << "sashfold: " << trace_stamp() << "turn " << total << " ms \xe2\x80\x94 "
                          << turn_events << " events";
                if (turn_resizes > 0)
                    std::cerr << " (" << turn_resizes << " sizes, the last " << browser.width() << "x" << browser.height() << ")";
                std::cerr << " " << wall_ms(events_done - turn_started).count() << " ms"
                          << (loaded ? ", a load " : ", no load ") << wall_ms(load_done - events_done).count() << " ms"
                          << " (commit " << spent.commit_ms << " ms, waited " << loader.census().total().waited_ms - turn_waited
                          << " ms for what was asked ahead)"
                          << ", scripts " << wall_ms(scripts_done - load_done).count() << " ms"
                          << ", engine " << engine.engine_ms << " ms (parse " << engine.parse_ms << " ms, "
                          << engine.bodies_parsed_late << " bodies of it late in " << engine.late_parse_ms << " ms, compile "
                          << engine.compile_ms << " ms, gc " << engine.gc_ms << " ms in " << engine.collections
                          << ", run " << engine.run_ms() << " ms"
                          << (engine.vm_ms > 0 || engine.natives_ms > 0
                                     ? " [bytecode " + std::to_string(static_cast<long>(engine.vm_ms + 0.5)) + " ms, natives "
                                         + std::to_string(static_cast<long>(engine.natives_ms + 0.5)) + " ms]"
                                     : std::string())
                          << ", caches " << engine.ic_hits << " hits of " << engine.ic_hits + engine.ic_misses
                          << ")"
                          << ", frame " << wall_ms(frame_done - scripts_done).count() << " ms [styles " << spent.restyles
                          << " in " << spent.restyle_ms << " ms, layouts " << spent.relayouts << " (" << spent.layouts_kept << " kept) in " << spent.relayout_ms
                          << " ms, frames' documents " << spent.frames_ms << " ms, sheets " << spent.sheets_ms
                          << " ms (fonts " << spent.fonts_ms << " ms, compile " << spent.style_compile_ms
                          << " ms), pictures " << spent.images_ms << " ms, paint " << spent.paint_ms << " ms (" << spent.scroll_paint_ms << " apart, " << spent.scroll_strip_paints << " band runs, view " << spent.view_band_paints << " painted " << spent.view_band_reuses << " kept, signed in " << spent.band_sign_ms << " ms), present "
                          << presented << " ms]\n";
            }
        }
        // A new build's first start: it has, once its window has been up
        // a while with the start page on it.
        if (!update_trial.empty() && !present_ms.empty() && clock::now() - started >= std::chrono::seconds(ui::trial_seconds)) {
            ui::end_trial(update_trial);
            update_trial.clear();
        }
        if (first_present_ms == 0 && !browser.has_pending_load() && !present_ms.empty()) {
            // The start page is on the frame, and nothing is left to load:
            // one moment today, two once pictures arrive after the page.
            first_present_ms = wall_ms(clock::now() - started).count();
            loaded_ms = first_present_ms;
        }
        std::string const title = browser.window_title();
        if (title != last_title) {
            window->set_title(title);
            last_title = title;
        }
        window->set_cursor(browser.cursor());

        // A theme chosen from the palette is on already; the window follows
        // that file from here on and keeps the choice for the next start.
        if (std::optional<std::string> const chosen = browser.take_theme_request()) {
            report_theme_pictures(browser);
            theme_file = *chosen;
            theme_stamp = std::filesystem::last_write_time(theme_file, error);
        }
        // What a setting does outside the browser, as it changes: whether
        // the filter lists judge requests, and whether the update check runs.
        if (std::uint64_t const changes = browser.settings_changes(); changes != settings_acted_on) {
            settings_acted_on = changes;
            ui::Settings const set = browser.settings();
            loader.set_filtering(set.content_blocking);
            if (bool const checks = update_check_wanted && !profile_path.empty() && set.check_for_updates; checks != update_checks) {
                update_checks = checks;
                browser.set_update_notice(checks ? newer_release() : std::string(), checks, false, replaces_itself);
            }
        }
        // The settings are a file of readable text: edit it and the browser
        // follows, as it does a theme's. (What the browser wrote itself
        // reads back as what it holds, and changes nothing.)
        if (!profile_path.empty()) {
            auto const now = std::chrono::steady_clock::now();
            if (now - last_settings_check > std::chrono::milliseconds(500)) {
                last_settings_check = now;
                std::filesystem::file_time_type const stamp = std::filesystem::last_write_time(profile_path / "settings.json", error);
                if (!error && stamp != settings_stamp) {
                    settings_stamp = stamp;
                    if (std::optional<std::string> const text = read_text_file(profile_path / "settings.json");
                        text && saved_files["settings.json"] == browser.profile_file_changes("settings.json")
                        && *text != browser.profile_file("settings.json")) {
                        if (browser.restore_profile_file("settings.json", *text))
                            saved_files["settings.json"] = browser.profile_file_changes("settings.json");
                    }
                }
            }
        }
        // Themes are data: edit the file and the window follows.
        if (!theme_file.empty()) {
            auto const now = std::chrono::steady_clock::now();
            if (now - last_theme_check > std::chrono::milliseconds(500)) {
                last_theme_check = now;
                std::filesystem::file_time_type const stamp
                    = std::filesystem::last_write_time(theme_file, error);
                if (!error && stamp != theme_stamp) {
                    theme_stamp = stamp;
                    browser.set_theme(load_theme(theme_file));
                    report_theme_pictures(browser);
                }
            }
        }
        if (appearance_moved->exchange(false))
            browser.desktop_appearance_changed();
        // A theme put into the folder while the window is open is there to
        // choose the next time the list is opened.
        if (!user_themes.empty()) {
            auto const now = std::chrono::steady_clock::now();
            if (now - last_themes_check > std::chrono::milliseconds(2000)) {
                last_themes_check = now;
                std::filesystem::file_time_type const stamp = std::filesystem::last_write_time(user_themes, error);
                if (!error && stamp != themes_stamp) {
                    themes_stamp = stamp;
                    convert_dropped_themes(user_themes);
                    // Converting writes into the folder: its time as it is now.
                    themes_stamp = std::filesystem::last_write_time(user_themes, error);
                    browser.set_theme_presets(all_theme_presets(theme_path, user_themes));
                }
            }
        }
        // The new-tab page's weather, one question at a time. (Nothing asks
        // for it unless its widget is on a page and has a place.)
        if (weather_ticket && weather_ticket->done()) {
            net::FetchResult answer = weather_ticket->take();
            weather_ticket.reset();
            browser.answer_weather(answer.response && answer.response->status == 200 ? std::optional(std::string(answer.response->body.begin(), answer.response->body.end()))
                                                                                     : std::nullopt);
        }
        if (!weather_ticket) {
            if (std::optional<std::string> const asked = browser.take_weather_question()) {
                if (std::optional<net::Url> const address = net::parse_url(*asked))
                    weather_ticket = loader.ask_plainly(*address);
                else
                    browser.answer_weather(std::nullopt);
            }
        }
        // Once a day: which release is the latest? The answer is the
        // redirect to that release's page, taken when the pool has it.
        if (update_checks) {
            if (!update_ticket && ui::update_check_due(update_state, unix_seconds_now())) {
                if (std::optional<net::Url> const address = net::parse_url(ui::latest_release_address))
                    update_ticket = loader.ask_plainly(*address);
                // Asked now whatever comes of it: a question that fails is
                // put again tomorrow, not at every turn of this loop.
                update_state.checked = unix_seconds_now();
                update_state_changed = true;
            } else if (update_ticket && update_ticket->done()) {
                net::FetchResult const answer = update_ticket->take();
                update_ticket.reset();
                std::string const* const location = answer.response ? net::find_header(answer.response->headers, "location") : nullptr;
                if (std::optional<std::string> const latest = location ? ui::release_named_by(*location) : std::nullopt;
                    latest && *latest != update_state.latest) {
                    update_state.latest = *latest;
                    update_state_changed = true;
                    browser.set_update_notice(newer_release(), true, false, replaces_itself);
                }
            }
            if (replaces_itself) {
                if (std::string const newer = newer_release(); !release_ticket && !newer.empty() && newer != release_asked_for) {
                    release_asked_for = newer;
                    release_ticket = loader.fetch_release(newer, SASHFOLD_VERSION, release_waits_in);
                } else if (release_ticket && release_ticket->done()) {
                    net::FetchResult const kept = release_ticket->take();
                    release_ticket.reset();
                    if (kept.response) {
                        release_waiting = release_asked_for;
                        browser.set_update_notice(release_waiting, true, true, true);
                    } else {
                        std::cerr << "sashfold: release " << release_asked_for << " was not fetched: " << kept.error << "\n";
                    }
                }
            }
        }
        bool const profile_owed = save_profile(false);
        if (!stepped && !browser.load_ready()) {
            // Sleep until input, the theme check, the next page timer, or
            // the profile write that is owed — and, while a fetch is on its
            // way, a moment at most: its arrival is looked for again then.
            int timeout = theme_file.empty() ? (user_themes.empty() ? -1 : 2000) : 500;
            // (A page with a thread of its own looks for its own fetches,
            // and wakes this one when it has something to show.)
            if (browser.has_pending_load() && !browser.page_threads())
                timeout = timeout < 0 ? 8 : std::min(timeout, 8);
            if (weather_ticket)
                timeout = timeout < 0 ? 100 : std::min(timeout, 100);
            if (std::optional<double> const due = browser.next_timer_ms()) {
                int const ms = static_cast<int>(std::ceil(*due));
                timeout = timeout < 0 ? ms : std::min(timeout, ms);
            }
            if (profile_owed)
                timeout = timeout < 0 ? 1000 : std::min(timeout, 1000);
            if (exit_after_ms > 0) {
                int const left = std::max(1, exit_after_ms - static_cast<int>(wall_ms(clock::now() - started).count()));
                timeout = timeout < 0 ? left : std::min(timeout, left);
            }
            if (next_drive_step < drive_steps.size()) {
                int const left = std::max(1, static_cast<int>(drive_steps[next_drive_step].at_ms - wall_ms(clock::now() - started).count()));
                timeout = timeout < 0 ? left : std::min(timeout, left);
            }
            window->wait(timeout);
        }
    }
    // What the reader has the browser forget as it closes goes now, and
    // the profile is written without it.
    browser.clear_for_close();
    save_profile(true);
    if (trace_frames || exit_after_ms > 0) {
        std::cerr << std::fixed << std::setprecision(1) << "sashfold: " << trace_stamp() << "the window's thread was held for "
                  << held_ms << " ms in " << turns_over_50 << " turns of 50 ms and more (" << turns_over_250
                  << " of 250 ms and more), the longest " << longest_turn_ms << " ms\n";
    }
    if (!timings_path.empty()) {
        std::vector<double> sorted = present_ms;
        std::sort(sorted.begin(), sorted.end());
        std::ofstream out(timings_path, std::ios::binary);
        out << std::fixed << std::setprecision(1) << "{\n"
            << "  \"url\": " << json_string(start_url) << ",\n"
            << "  \"first_present_ms\": " << first_present_ms << ",\n"
            << "  \"loaded_ms\": " << loaded_ms << ",\n"
            << "  \"ran_ms\": " << wall_ms(clock::now() - started).count() << ",\n"
            << "  \"presents\": " << present_ms.size() << ",\n"
            << "  \"window_thread_cpu_ms\": " << thread_cpu_ms() << ",\n"
            << "  \"present_ms\": { \"median\": " << (sorted.empty() ? 0.0 : sorted[sorted.size() / 2])
            << ", \"max\": " << (sorted.empty() ? 0.0 : sorted.back()) << " },\n"
            << "  \"shell\": " << profile_json(profile_since(browser.profile(), base_profile)) << ",\n"
            << "  \"layers\": " << layers_json(window->layers_account()) << ",\n"
            << "  \"engine\": " << engine_json(browser.engine_account()) << ",\n"
            << "  \"network\": " << census_json(loader.census()) << ",\n"
            << "  \"revocation\": { \"fetches\": " << net::revocation_stats().fetches << ", \"ms\": "
            << net::revocation_stats().ms << ", \"bytes\": " << net::revocation_stats().bytes << " }\n}\n";
        if (!out) {
            std::cerr << "error: could not write " << timings_path << "\n";
            return 1;
        }
    }
    return 0;
}

} // namespace

#if defined(SASHFOLD_SELF_UPDATE) && (defined(__linux__) || defined(_WIN32))
#if defined(_WIN32)
#include <windows.h>
#else
#include <csignal>
#include <sys/wait.h>
#include <unistd.h> // fork and execv: the one place a program is started, before the right to is given up
#endif

namespace {

// This program, by its true path.
std::filesystem::path own_program()
{
    std::error_code error;
#if defined(_WIN32)
    std::wstring path(32768, L'\0');
    DWORD const length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size())
        return {};
    path.resize(length);
    return std::filesystem::path(path);
#else
    std::filesystem::path program = std::filesystem::canonical("/proc/self/exe", error);
    return error ? std::filesystem::path() : program;
#endif
}

std::uint64_t own_process_id()
{
#if defined(_WIN32)
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(getpid());
#endif
}

// Whether the process that watches a trial is still there (and so the
// trial is its to settle, not this start's).
bool still_running(std::uint64_t id)
{
    if (id == 0 || id == own_process_id())
        return false;
#if defined(_WIN32)
    HANDLE const process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(id));
    if (!process)
        return false;
    bool const running = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return running;
#else
    return kill(static_cast<pid_t>(id), 0) == 0 || errno == EPERM;
#endif
}

// The program in `program` started with what this one was given; with
// `trial` named, that run is the trial of the build in it. Its exit code,
// once it has ended (`wait`), or whether it started at all.
#if defined(_WIN32)
int start_program(std::filesystem::path const& program, std::string const& trial, bool wait)
{
    std::wstring const name = L"SASHFOLD_UPDATE_TRIAL";
    SetEnvironmentVariableW(name.c_str(), trial.empty() ? nullptr : std::filesystem::path(trial).wstring().c_str());
    std::wstring command = GetCommandLineW();
    STARTUPINFOW startup {};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION started {};
    if (!CreateProcessW(program.wstring().c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &started))
        return -1;
    CloseHandle(started.hThread);
    DWORD code = 0;
    if (wait) {
        WaitForSingleObject(started.hProcess, INFINITE);
        GetExitCodeProcess(started.hProcess, &code);
    }
    CloseHandle(started.hProcess);
    return static_cast<int>(code);
}
#endif

// The build that was just put in place starts, watched: should it end
// before it has said it started, the program before it is put back, the
// version is remembered as one that failed here, and the previous program
// takes the start. Returns only when nothing could be started at all.
[[noreturn]] void watch_first_start(std::filesystem::path const& program, char** argv, std::string const& profile,
    std::string const& version)
{
#if defined(_WIN32)
    static_cast<void>(argv); // Windows starts it from the command line as it was typed
#endif
    std::string const trial = ui::trial_file(profile);
    ui::begin_trial(trial, { version, SASHFOLD_VERSION, own_process_id() });
    bool failed = false;
    int code = 0;
#if defined(_WIN32)
    code = start_program(program, trial, true);
    // Ended unasked before its window had been up a while: anything but a
    // clean exit, a console's Ctrl+C (STATUS_CONTROL_C_EXIT) excepted.
    failed = ui::read_trial(trial).has_value() && code != 0 && static_cast<DWORD>(code) != 0xC000013Au;
#else
    pid_t const child = fork();
    if (child == 0) {
        setenv("SASHFOLD_UPDATE_TRIAL", trial.c_str(), 1);
        execv(program.c_str(), argv);
        _exit(127);
    }
    if (child > 0) {
        // The terminal's Ctrl+C is the new program's to hear, not this watcher's.
        std::signal(SIGINT, SIG_IGN);
        std::signal(SIGQUIT, SIG_IGN);
        int status = 0;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) { }
        bool const asked_to_end = WIFSIGNALED(status)
            && (WTERMSIG(status) == SIGINT || WTERMSIG(status) == SIGTERM || WTERMSIG(status) == SIGHUP || WTERMSIG(status) == SIGKILL);
        code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        failed = ui::read_trial(trial).has_value() && !asked_to_end && code != 0;
    } else {
        failed = false; // no child: the new program starts unwatched, below
    }
    if (child < 0) {
        ui::end_trial(trial);
        execv(program.c_str(), argv);
        std::exit(127);
    }
#endif
    ui::end_trial(trial);
    if (!failed)
        std::exit(code);
    std::string why;
    if (!ui::restore_previous(program.string(), &why)) {
        std::cerr << "sashfold: " << version << " did not start, and " << SASHFOLD_VERSION << " could not be put back: " << why << "\n";
        std::exit(code);
    }
    ui::refuse_release(profile, version);
    std::cerr << "sashfold: " << version << " did not start (exit " << code << "); went back to " << SASHFOLD_VERSION
              << ", and " << version << " will not be fetched again\n";
#if defined(_WIN32)
    std::exit(start_program(program, {}, false) < 0 ? code : 0);
#else
    execv(program.c_str(), argv);
    std::exit(code);
#endif
}

}

// Before anything else a start does: a release the last run fetched, checked
// and kept is checked again — from the bytes on disk, which the profile's
// folder cannot vouch for — and put in place of this program, which then
// starts the new one and watches its first start (above). A trial a start
// finds that no one watches — the machine went down in it — is taken as
// failed. Only a run that opens the window on a profile does any of it; a
// tool's run changes nothing of the reader's.
void install_waiting_release(int argc, char** argv)
{
    static constexpr std::string_view not_a_window[] = { "--script", "--render", "--fetch", "--dump-dom", "--font-sampler",
        "--font-info", "--bench", "--import-theme", "--smoke", "--font-list", "--no-update-check", "-h", "--help" };
    std::string profile;
    for (int i = 1; i < argc; ++i) {
        std::string_view const arg = argv[i];
        if (arg == "--profile" && i + 1 < argc)
            profile = argv[++i];
        else if (std::ranges::find(not_a_window, arg) != std::end(not_a_window))
            return;
    }
    if (char const* const asked = std::getenv("SASHFOLD_UPDATE_CHECK"); asked != nullptr && asked[0] == '0')
        return;
    if (profile.empty())
        profile = default_profile_directory();
    std::filesystem::path const program = own_program();
    if (program.empty() || !ui::can_replace_itself(program.parent_path().string()))
        return;
    std::error_code error;
#if defined(_WIN32)
    // The program a release moved aside last time, free to go now.
    std::filesystem::remove(program.string() + ".replaced", error);
#endif
    // A trial no one is watching, of this very build: it never said it
    // started. (This start is that build's again, so it may well start this
    // time — but the reader has been left once already.)
    std::string const trial_path = ui::trial_file(profile);
    if (std::getenv("SASHFOLD_UPDATE_TRIAL") == nullptr) {
        if (std::optional<ui::Trial> const trial = ui::read_trial(trial_path); trial && !still_running(trial->watcher)) {
            ui::end_trial(trial_path);
            std::string why;
            if (trial->version == SASHFOLD_VERSION && ui::restore_previous(program.string(), &why)) {
                ui::refuse_release(profile, trial->version);
                std::cerr << "sashfold: " << trial->version << " did not start last time; went back to " << trial->previous << "\n";
#if defined(_WIN32)
                std::exit(start_program(program, {}, false) < 0 ? 1 : 0);
#else
                execv(program.c_str(), argv);
#endif
            }
        }
    }
    std::string const waits_in = ui::staging_folder(profile);
    if (!ui::staged_version(waits_in))
        return;
    ui::StagedOutcome const outcome = ui::apply_staged_release(waits_in, program.parent_path().string(), SASHFOLD_VERSION);
    if (outcome.what == ui::StagedOutcome::What::Refused) {
        std::cerr << "sashfold: release " << outcome.version << " was not installed: " << outcome.why << "\n";
    } else if (outcome.what == ui::StagedOutcome::What::Installed) {
        std::cerr << "sashfold: updated to " << outcome.version << " (the program before it is kept beside it, as "
                  << program.filename().string() << ".previous)\n";
        watch_first_start(program, argv, profile, outcome.version);
    }
}
#endif

// The pages of the web are in a process of their own where the system can keep
// one apart (Linux, with Landlock): in the window always, in a script's run
// where SASHFOLD_PAGE_PROCESS=1 says so. SASHFOLD_PAGE_PROCESS=0 leaves them
// on threads of the window's process, to compare the two.
bool asked_for_page_process()
{
    char const* const asked = std::getenv("SASHFOLD_PAGE_PROCESS");
    return asked != nullptr && *asked == '1';
}
bool refused_page_process()
{
    auto const no = [](char const* name) {
        char const* const asked = std::getenv(name);
        return asked != nullptr && *asked == '0';
    };
    return no("SASHFOLD_PAGE_PROCESS") || no("SASHFOLD_ENGINES"); // (a shell that is whole has its pages in it)
}
// Whether no run without a window is named. Read ahead of the rest of the
// command line: a process is split off before there is a thread.
bool opens_the_window(int argc, char** argv)
{
    static constexpr std::string_view runs[] = { "--script", "--render", "--bench", "--import-theme", "--fetch", "--dump-dom", "--font-sampler",
        "--font-info", "--font-list", "--smoke", "--version", "--help" };
    return std::none_of(argv + 1, argv + argc, [](char const* arg) { return std::ranges::find(runs, std::string_view(arg)) != std::end(runs); });
}

int main(int argc, char** argv)
{
#if defined(SASHFOLD_SELF_UPDATE) && (defined(__linux__) || defined(_WIN32))
    install_waiting_release(argc, argv);
#endif
    trace_seconds(); // the trace clock's origin is the start of the process
#ifndef _WIN32
    // A pipe whose reader has gone away (a paste or a drop another program
    // stopped reading, a print job the portal closed) fails the write; it
    // does not end the browser.
    std::signal(SIGPIPE, SIG_IGN);
#endif
    // Before anything runs script on this thread: the room a page's
    // recursion has is the room V8 gives it, and every realm made here
    // reads the stack it is on for its budget.
    platform::widen_main_thread_stack(platform::script_stack_bytes);
    // An extension's companion program is started by a process split off for
    // that alone, which is sent names and looks the programs up itself.
    platform::split_off_program_starter(&ext::program_of_native_host);
    // The processes that the web's pages are in come from one split off here,
    // which holds nothing of the reader's yet.
    if (bool const said = asked_for_page_process(); said || (opens_the_window(argc, argv) && !refused_page_process())) {
        if (!ui::Browser::split_off_pages(platform::system_font_directories()) && said)
            std::cerr << "the web's pages have no process of their own to be in on this system\n";
    }
    // Before a byte is read from anywhere: the right to start a program,
    // and the calls only an intruder has a use for, are given up for good
    // (platform/Confine.h). SASHFOLD_CONFINE=0 keeps them, for a tool that
    // must be run from inside the process.
    if (char const* const confine = std::getenv("SASHFOLD_CONFINE"); confine == nullptr || confine[0] != '0')
        platform::forbid_new_programs();
    std::vector<std::string> const args(argv + 1, argv + argc);
    std::string mode;
    std::string input;
    std::string output = "sashfold-out.png";
    bool output_given = false;
    std::string start_url;
    std::string theme_path = default_theme_path(argv[0]);
    std::string blocklists_path = default_blocklists_path(argv[0]);
    std::optional<std::string> downloads;
    std::optional<std::string> profile;
    if (char const* const asked = std::getenv("SASHFOLD_UPDATE_CHECK"); asked != nullptr && asked[0] == '0')
        update_check_wanted = false;
    std::string font_path;
    // Files named on the command line, installed as if the machine had them:
    // what lets a render be taken in the same font world a test scores in.
    std::vector<std::string> added_fonts;
    std::string fonts_mode; // "system" or "builtin"; empty picks per mode
    int width = 0;
    int height = 0;
    int runs = 5;
    int exit_after_ms = 0; // the window ends itself after this many milliseconds; 0 never
    std::string timings_path; // where a headless window run writes what it measured
    std::string frames_dir; // where it saves the frames it showed, one each --frame-every
    double frame_every_ms = 5000;
    long js_heap_limit_mb = -1; // a page's script heap, MB; -1 takes it from the machine's memory, 0 is none
    long memory_ceiling_mb = -1; // the whole process, MB, for the window's memory watch; the same
    bool update_goldens = false;
    RenderExtras extras;
    // The first option met that only a run without a window reads: given
    // with no such run named, the command is a mistyped one.
    std::string windowless_option;
    static constexpr std::string_view windowless_options[] = { "--dump-layout", "--dump-a11y", "--no-scripts",
        "--script-time", "--report", "--gaps", "--dump-live-dom", "--thumbnail", "--thumbnail-width", "--max-height", "-o",
        "--output", "--runs", "--update-goldens" };

    auto const value_after = [&](std::size_t& i, std::string& into) {
        if (i + 1 >= args.size()) {
            std::cerr << "error: " << args[i] << " needs a value\n";
            return false;
        }
        into = args[++i];
        return true;
    };
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string const& arg = args[i];
        if (windowless_option.empty()
            && std::ranges::find(windowless_options, arg) != std::end(windowless_options))
            windowless_option = arg;
        if (arg == "--theme") {
            if (!value_after(i, theme_path))
                return usage(argv[0]);
        } else if (arg == "--blocklists") {
            if (!value_after(i, blocklists_path))
                return usage(argv[0]);
        } else if (arg == "--downloads") {
            std::string directory;
            if (!value_after(i, directory))
                return usage(argv[0]);
            downloads = directory;
        } else if (arg == "--profile") {
            std::string directory;
            if (!value_after(i, directory))
                return usage(argv[0]);
            profile = directory;
        } else if (arg == "--no-update-check") {
            update_check_wanted = false;
        } else if (arg == "--proxy") {
            std::string address;
            if (!value_after(i, address))
                return usage(argv[0]);
            net::ProxyConfig config;
            if (address != "direct") {
                std::optional<net::ProxyServer> const server = net::parse_proxy_address(address);
                if (!server || server->direct()) {
                    std::cerr << "--proxy takes a proxy's address (host:port, with http://, https://, socks5:// or socks4:// in front), or \"direct\"\n";
                    return 2;
                }
                config.mode = net::ProxyConfig::Mode::Manual;
                config.fallback = *server;
            }
            proxy_asked = config;
            // (A run with no window has no settings to stand in place of.)
            net::set_proxy_config(config);
        } else if (arg == "--script" || arg == "--render" || arg == "--fetch" || arg == "--dump-dom"
            || arg == "--font-sampler" || arg == "--font-info" || arg == "--bench" || arg == "--import-theme") {
            mode = arg;
            if (!value_after(i, input))
                return usage(argv[0]);
        } else if (arg == "--font") {
            if (!value_after(i, font_path))
                return usage(argv[0]);
        } else if (arg == "--add-font") {
            std::string file;
            if (!value_after(i, file))
                return usage(argv[0]);
            added_fonts.push_back(file);
        } else if (arg == "--fonts") {
            if (!value_after(i, fonts_mode))
                return usage(argv[0]);
            if (fonts_mode != "system" && fonts_mode != "builtin") {
                std::cerr << "error: --fonts takes system or builtin\n";
                return usage(argv[0]);
            }
        } else if (arg == "--smoke" || arg == "--font-list") {
            mode = arg;
        } else if (arg == "--update-goldens") {
            update_goldens = true;
        } else if (arg == "--dump-layout") {
            extras.dump_layout = true;
        } else if (arg == "--dump-a11y") {
            extras.dump_a11y = true;
        } else if (arg == "--no-scripts") {
            extras.scripts = false;
        } else if (arg == "--script-time") {
            std::string text;
            if (!value_after(i, text))
                return usage(argv[0]);
            extras.script_time_ms = std::max(0, std::atoi(text.c_str()));
        } else if (arg == "--runs") {
            std::string text;
            if (!value_after(i, text))
                return usage(argv[0]);
            runs = std::clamp(std::atoi(text.c_str()), 1, 1000);
        } else if (arg == "--exit-after") {
            std::string text;
            if (!value_after(i, text))
                return usage(argv[0]);
            exit_after_ms = std::max(0, std::atoi(text.c_str()));
        } else if (arg == "--frames-to") {
            if (!value_after(i, frames_dir))
                return usage(argv[0]);
        } else if (arg == "--frame-every") {
            std::string text;
            if (!value_after(i, text))
                return usage(argv[0]);
            frame_every_ms = std::max(100, std::atoi(text.c_str()));
        } else if (arg == "--timings") {
            if (!value_after(i, timings_path))
                return usage(argv[0]);
        } else if (arg == "--drive") {
            std::string path;
            if (!value_after(i, path))
                return usage(argv[0]);
            if (!read_drive_file(path)) {
                std::cerr << "error: could not read " << path << "\n";
                return 1;
            }
        } else if (arg == "--trace-frames") {
            trace_frames = true;
        } else if (arg == "--js-heap-limit" || arg == "--memory-ceiling") {
            // Megabytes; 0 is none.
            std::string text;
            if (!value_after(i, text))
                return usage(argv[0]);
            char* end = nullptr;
            long const megabytes = std::strtol(text.c_str(), &end, 10);
            if (end == text.c_str() || *end != '\0' || megabytes < 0 || megabytes > 1024L * 1024L) {
                std::cerr << "error: " << arg << " takes megabytes, 0 for none\n";
                return usage(argv[0]);
            }
            (arg == "--js-heap-limit" ? js_heap_limit_mb : memory_ceiling_mb) = megabytes;
        } else if (arg == "--width" || arg == "--height") {
            std::string text;
            if (!value_after(i, text))
                return usage(argv[0]);
            (arg == "--width" ? width : height) = std::max(64, std::atoi(text.c_str()));
        } else if (arg == "--scale") {
            std::string text;
            if (!value_after(i, text))
                return usage(argv[0]);
            double const factor = std::atof(text.c_str());
            if (!(factor >= 0.5 && factor <= 8))
                return usage(argv[0]);
            g_device_scale = static_cast<float>(factor);
        } else if (arg == "-o" || arg == "--output") {
            if (!value_after(i, output))
                return usage(argv[0]);
            output_given = true;
        } else if (arg == "--report") {
            if (!value_after(i, extras.report))
                return usage(argv[0]);
        } else if (arg == "--gaps") {
            if (!value_after(i, extras.gaps))
                return usage(argv[0]);
        } else if (arg == "--dump-live-dom") {
            if (!value_after(i, extras.live_dom))
                return usage(argv[0]);
        } else if (arg == "--thumbnail") {
            if (!value_after(i, extras.thumbnail))
                return usage(argv[0]);
        } else if (arg == "--thumbnail-width" || arg == "--max-height") {
            std::string text;
            if (!value_after(i, text))
                return usage(argv[0]);
            (arg == "--max-height" ? extras.max_height : extras.thumbnail_width)
                = std::max(0, std::atoi(text.c_str()));
        } else if (arg == "-h" || arg == "--help") {
            usage(argv[0]);
            return 0;
        } else if (arg.starts_with("-")) {
            std::cerr << "error: unrecognized argument '" << arg << "'\n";
            return usage(argv[0]);
        } else {
            start_url = arg;
        }
    }

    // With no run named the window opens, on the reader's own profile. An
    // option only a windowless run reads says that is not what was meant —
    // `--dump-layout page.html` with `--render` left out — so nothing opens.
    if (mode.empty() && !windowless_option.empty()) {
        std::cerr << "error: " << windowless_option
                  << " goes with --render, --bench or --script, and none was named; no window was opened\n";
        return usage(argv[0]);
    }

    // The machine's fonts serve the window, --render and --bench. The script
    // harness renders the built-in face alone unless told otherwise: its
    // goldens must match on every OS.
    bool const system_fonts = fonts_mode.empty() ? mode != "--script" : fonts_mode == "system";
    text::FontManager::instance().set_system_fonts(system_fonts);

    // A font file named here joins the catalogue as an installed face would,
    // after the system fonts are settled so that --fonts builtin --add-font
    // reaches exactly the faces asked for. A file that holds no outlined
    // face is an error rather than a silent nothing: a mistyped path would
    // otherwise lay the page out in a different font than the one intended,
    // which is the whole reason this flag exists.
    for (std::string const& file : added_fonts) {
        std::size_t outlined = 0;
        for (text::FaceInfo const& info : text::TrueTypeFont::scan_file(file))
            outlined += info.has_outlines ? 1 : 0;
        if (outlined == 0) {
            std::cerr << "error: --add-font " << file << ": no outlined face to install\n";
            return 1;
        }
        text::FontManager::instance().add_font_file(file);
    }

    render_blocklists_path = blocklists_path;
    if (char const* const asked = std::getenv("SASHFOLD_ENGINES"); asked && *asked)
        engines = *asked == '0' ? Engines::Off : Engines::On;
    if (char const* const asked = std::getenv("SASHFOLD_TRACE_FRAMES"); asked && *asked && *asked != '0')
        trace_frames = true;
    js_heap_limit = js_heap_limit_mb >= 0 ? static_cast<std::size_t>(js_heap_limit_mb) * 1024u * 1024u
                                          : platform::js_heap_limit_for(platform::physical_memory_bytes());
    // Only the window makes sound. Every other mode is a run nobody is
    // listening to — a render, a replay, a benchmark — and a page's media in
    // one must never reach the machine's speakers, whatever a host hook says
    // or forgets to: the sound server they would open is named as one that
    // does not exist.
    if (!mode.empty()) {
#ifdef _WIN32
        _putenv_s("PULSE_SERVER", "unix:/nonexistent/sashfold-headless");
#else
        setenv("PULSE_SERVER", "unix:/nonexistent/sashfold-headless", 1);
#endif
    }
    if (mode == "--script")
        return run_script_mode(input, update_goldens, width ? width : 1024, height ? height : 720,
            theme_path, blocklists_path, downloads.value_or(""));
    // The runs that load pages from the network — the window and --render —
    // keep their writes to the folders they were given (platform/Confine.h):
    // from here on nothing else the user owns can be changed. The folders
    // are made first; a name can only be kept writable once it is there.
    std::vector<std::string> writable;
    auto const keep_folder = [&writable](std::filesystem::path const& folder) {
        if (folder.empty())
            return;
        std::error_code error;
        std::filesystem::path const whole = std::filesystem::absolute(folder, error);
        std::filesystem::create_directories(whole, error);
        if (std::filesystem::is_directory(whole, error))
            writable.push_back(whole.string());
    };
    // A file a run was told to write is made beside whatever else is in
    // its folder, so the folder is what is kept.
    auto const keep_folder_of = [&keep_folder](std::string const& file) {
        if (file.empty())
            return;
        std::error_code error;
        keep_folder(std::filesystem::absolute(file, error).parent_path());
    };
    // The window also keeps the security keys plugged in now writable
    // (platform/linux/FidoHidLinux.h says how a later one is reached).
    auto const keep_writes = [&]([[maybe_unused]] bool security_keys) {
        // The instruments named in the environment write where they say.
        for (char const* const name : { "SASHFOLD_JIT_DUMP", "SASHFOLD_EVAL_TRACE_DIR", "SASHFOLD_NET_TRACE_DIR" }) {
            if (char const* const folder = std::getenv(name); folder != nullptr && *folder)
                keep_folder(folder);
        }
        if (char const* const file = std::getenv("SASHFOLD_MISS_CENSUS"); file != nullptr && *file)
            keep_folder_of(file);
        // The window's debug log keeps a keymap it could not read there.
        if (std::getenv("SASHFOLD_WAYLAND_DEBUG") != nullptr) {
            if (char const* const runtime = std::getenv("XDG_RUNTIME_DIR"); runtime != nullptr && *runtime)
                keep_folder(runtime);
        }
        if (char const* const confine = std::getenv("SASHFOLD_CONFINE"); confine != nullptr && confine[0] == '0')
            return;
        std::string why_not;
        std::vector<std::string> devices;
#if defined(__linux__)
        if (security_keys)
            devices = platform::security_key_nodes();
        // The reader's keys, saved passwords and other browsers' profiles are
        // not this process's to read (platform/linux/SecretPlaces.h).
        if (!platform::keep_from_reading(platform::secret_places(), writable, &why_not) && std::getenv("SASHFOLD_CONFINE") != nullptr)
            std::cerr << "confine: the places that hold secrets can be read: " << why_not << "\n";
        why_not.clear();
#endif
        if (!platform::keep_writes_to(writable, devices, &why_not) && std::getenv("SASHFOLD_CONFINE") != nullptr)
            std::cerr << "confine: writes are not kept to the run's folders: " << why_not << "\n";
    };
    if (mode == "--render") {
        keep_folder_of(output);
        for (std::string const* const file : { &extras.report, &extras.gaps, &extras.thumbnail, &extras.live_dom })
            keep_folder_of(*file);
        keep_writes(false);
        return render_page(input, output, width ? width : 800, height ? height : 720, extras);
    }
    if (mode == "--bench")
        return bench(input, runs, width ? width : 1100, height ? height : 800, extras.report, theme_path, blocklists_path,
            downloads.value_or(""));
    if (mode == "--import-theme")
        return import_theme(input,
            output_given ? output : user_themes_directory(profile.value_or(default_profile_directory())));
    if (mode == "--fetch")
        return fetch_url(input, profile);
    if (mode == "--dump-dom")
        return dump_dom(input);
    if (mode == "--font-sampler")
        return font_sampler(input, font_path);
    if (mode == "--font-info")
        return font_info(input);
    if (mode == "--font-list")
        return font_list();
    if (mode == "--smoke")
        return smoke_scene(output);
    // The window runs under the memory watch: one process holds every tab,
    // and a runaway must end here, saying where it was, and not at the
    // machine's memory with nothing said.
    std::string const window_profile = profile.value_or(default_profile_directory());
    std::string const window_downloads = downloads.value_or(default_downloads_directory());
    // Asked before the writes are kept in: whether this program's own
    // folder is one it may write a newer release into, at its next start.
    {
        std::error_code error;
        std::filesystem::path const program = std::filesystem::canonical(std::filesystem::absolute(argv[0], error), error);
        replaces_itself = !error && ui::can_replace_itself(program.parent_path().string());
    }
    // (A folder that was there before and is named on the command line keeps
    // the rights its owner gave it.)
    {
        std::error_code error;
        bool const made_now = !window_profile.empty() && !std::filesystem::exists(window_profile, error);
        keep_folder(window_profile);
        if (made_now)
            keep_from_other_accounts(window_profile);
    }
    keep_folder(window_downloads);
    keep_folder(frames_dir);
    keep_folder_of(timings_path);
    for (DriveStep const& step : drive_steps) {
        if (step.command == "dump-dom" || step.command == "dump-layout")
            keep_folder_of(step.argument);
    }
#if defined(__linux__)
    // The display, the sound server and the buses are reached through a process
    // that is asked for them by name, and the window's own may reach nothing
    // else on this machine (platform/linux/Doorkeeper.h).
    if (char const* const confine = std::getenv("SASHFOLD_CONFINE"); confine == nullptr || confine[0] != '0') {
        std::string why_not;
        if ((!platform::doorkeeper::split_off() || !platform::keep_to_the_network(&why_not)) && confine != nullptr)
            std::cerr << "confine: other programs' sockets are not kept from the window: " << why_not << "\n";
    }
#endif
    keep_writes(true);
    platform::MemoryWatch::start(memory_ceiling_mb >= 0
            ? static_cast<std::size_t>(memory_ceiling_mb) * 1024u * 1024u
            : platform::memory_ceiling_for(platform::physical_memory_bytes()));
    int const result = run_window(start_url, theme_path, blocklists_path,
        window_downloads, window_profile, argv[0],
        exit_after_ms, timings_path, frames_dir, frame_every_ms, width, height);
    if (result == 0)
        ui::end_trial(update_trial_to_end()); // a clean exit is a start that worked
    platform::MemoryWatch::stop();
    return result;
}
