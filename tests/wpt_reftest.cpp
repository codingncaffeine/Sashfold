#include "GpuCompare.h"
#include "bindings/Driver.h"
#include "bindings/LayoutOracle.h"
#include "bindings/Realm.h"
#include "core/Bitmap.h"
#include "core/Png.h"
#include "css/StyleResolver.h"
#include "css/Stylesheets.h"
#include "dom/Dom.h"
#include "html/DocumentBase.h"
#include "html/TreeBuilder.h"
#include "xml/Parser.h"
#include "layout/Layout.h"
#include "net/DataUrl.h"
#include "net/Url.h"
#include "paint/Painter.h"
#include "svg/Smil.h"
#include "platform/Audio.h"
#include "layout/SelectionStyle.h"
#include "text/FontManager.h"
#include "ui/Frames.h"
#include "ui/PageImages.h"
#include "silence.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef _WIN32
#include <csignal>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/prctl.h>
#endif
// The address sanitizer keeps its shadow in memory a data limit would refuse.
#if defined(__SANITIZE_ADDRESS__)
#define SASHFOLD_ADDRESS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SASHFOLD_ADDRESS_SANITIZER 1
#endif
#endif

// Scores the engine on the Web Platform Tests' reference tests. Every
// test under the listed directories that names a reference with
// <link rel="match"> or <link rel="mismatch"> is rendered at WPT's 800x600
// viewport, and so is each reference, from the same checkout with the
// same engine: a match must be pixel-identical (or within the test's own
// <meta name="fuzzy"> allowance), a mismatch must differ, and references
// may chain — the rules are the manifest's and wptrunner's, mirrored here.
// The crash tests under the same directories are run too (a file named
// *-crash.* or kept in a crashtests folder): each is loaded, scripted, laid
// out and painted in a process of its own, and passes when that process
// ends well with nothing left waiting.
// Pages resolve their references as if served from http://web-platform.test/
// so root-relative paths (the Ahem font, the shared references) land inside
// the checkout, and nothing touches the network. The committed baseline
// lists every passing test: a listed test that fails is a regression, a
// new pass is a ratchet to bless with --update.

using namespace sashfold;

namespace {

constexpr int viewport_width = 800;
constexpr int viewport_height = 600;
constexpr int max_chain_depth = 6;
constexpr std::size_t render_cache_size = 96;
constexpr std::string_view origin = "http://web-platform.test:8000";

std::optional<std::string> read_file(std::filesystem::path const& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return std::nullopt;
    std::ostringstream stream;
    stream << file.rdbuf();
    return std::move(stream).str();
}

std::string lowercased(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string trimmed(std::string_view text)
{
    std::size_t start = 0;
    std::size_t end = text.size();
    auto const is_space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
    while (start < end && is_space(text[start]))
        ++start;
    while (end > start && is_space(text[end - 1]))
        --end;
    return std::string(text.substr(start, end - start));
}

std::vector<std::string> split(std::string_view text, char separator)
{
    std::vector<std::string> out;
    std::string current;
    for (char const c : text) {
        if (c == separator) {
            out.push_back(current);
            current.clear();
        } else {
            current += c;
        }
    }
    out.push_back(current);
    return out;
}

std::string percent_decode(std::string_view text)
{
    auto const hex = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size() && hex(text[i + 1]) >= 0 && hex(text[i + 2]) >= 0) {
            out += static_cast<char>(hex(text[i + 1]) * 16 + hex(text[i + 2]));
            i += 2;
        } else {
            out += text[i];
        }
    }
    return out;
}

// --- Which files are tests: the manifest's rules --------------------------------------------

bool is_markup_extension(std::string const& extension)
{
    return extension == ".html" || extension == ".htm" || extension == ".xht" || extension == ".xhtml" || extension == ".svg";
}

// The content type the test server gives a file, by its name: what decides
// which parser reads it.
std::string content_type_for(std::string const& path)
{
    std::string const lower = lowercased(path.substr(0, path.find_first_of("?#")));
    if (lower.ends_with(".xht") || lower.ends_with(".xhtml"))
        return "application/xhtml+xml";
    if (lower.ends_with(".svg"))
        return "image/svg+xml";
    if (lower.ends_with(".xml"))
        return "text/xml";
    if (lower.ends_with(".html") || lower.ends_with(".htm"))
        return "text/html";
    return {};
}

// A file's document with no script run, for what it declares about itself.
std::unique_ptr<dom::Document> parse_for_info(std::string const& source, std::string const& path)
{
    auto document = std::make_unique<dom::Document>();
    std::string const type = content_type_for(path);
    if (xml::is_xml_type(type)) {
        xml::Options options;
        options.on_error = xml::OnError::Keep;
        (void)xml::parse_bytes_into(*document, source, options);
    } else {
        html::parse_document_bytes_into(*document, source);
    }
    return document;
}

// reference_file_re: (^|[-_])(not)?ref[0-9]*([-_]|$) over the name without its extension.
bool name_matches_reference(std::string const& stem)
{
    for (std::size_t i = 0; i + 3 <= stem.size(); ++i) {
        if (stem.compare(i, 3, "ref") != 0)
            continue;
        bool boundary_before = i == 0 || stem[i - 1] == '-' || stem[i - 1] == '_';
        if (!boundary_before && i >= 3 && stem.compare(i - 3, 3, "not") == 0)
            boundary_before = i == 3 || stem[i - 4] == '-' || stem[i - 4] == '_';
        if (!boundary_before)
            continue;
        std::size_t j = i + 3;
        while (j < stem.size() && stem[j] >= '0' && stem[j] <= '9')
            ++j;
        if (j == stem.size() || stem[j] == '-' || stem[j] == '_')
            return true;
    }
    return false;
}

// The manifest's type flag: what follows the last hyphen of the file's
// name, up to the first dot ("a-crash.https.html" → "crash").
std::string type_flag(std::string const& filename)
{
    std::string const name = filename.substr(0, filename.rfind('.'));
    std::size_t const dash = name.rfind('-');
    if (dash == std::string::npos)
        return {};
    std::string const flag = name.substr(dash + 1);
    return flag.substr(0, flag.find('.'));
}

// A crash test by the manifest's rules: a markup file whose type flag is
// "crash" or that is kept in a crashtests folder, outside the folders
// that hold no tests.
bool is_crash_candidate(std::string const& rel)
{
    std::vector<std::string> const parts = split(rel, '/');
    if (parts.size() < 2)
        return false;
    std::string const& filename = parts.back();
    if (!is_markup_extension(lowercased(std::filesystem::path(filename).extension().string())))
        return false;
    if (filename.starts_with(".") || filename.starts_with("MANIFEST") || parts[0] == "common")
        return false;
    bool in_crashtests = false;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        if (parts[i] == "resources" || parts[i] == "support" || parts[i] == "tools" || parts[i] == "reference")
            return false;
        in_crashtests = in_crashtests || parts[i] == "crashtests";
    }
    return in_crashtests || type_flag(filename) == "crash";
}

// The manifest's classification of a checkout-relative path (forward
// slashes): a reftest candidate, or not a test at all.
bool is_test_candidate(std::string const& rel)
{
    std::vector<std::string> const parts = split(rel, '/');
    if (parts.size() < 2)
        return false;
    std::string const& filename = parts.back();
    std::filesystem::path const name(filename);
    if (!is_markup_extension(lowercased(name.extension().string())))
        return false;
    if (filename.starts_with(".") || filename.starts_with("MANIFEST"))
        return false;
    if (parts[0] == "common")
        return false;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        if (parts[i] == "resources" || parts[i] == "support" || parts[i] == "tools"
            || parts[i] == "reference" || parts[i] == "crashtests" || parts[i] == "print")
            return false;
    }
    if (rel.starts_with("css/CSS2/archive/") || rel.starts_with("css/common/"))
        return false;
    std::string const stem = name.stem().string();
    if (name_matches_reference(stem))
        return false;
    std::string const flag = type_flag(filename);
    return flag != "manual" && flag != "visual" && flag != "crash" && flag != "print";
}

// --- What a page declares: references and fuzziness -------------------------------------------

struct Link {
    bool match; // rel=match, else rel=mismatch
    std::string href;
};

struct FuzzyRange {
    long min_difference = 0;
    long max_difference = 0;
    long min_pixels = 0;
    long max_pixels = 0;
};

struct PageInfo {
    // The variants the page declares: `<meta name="variant" content="?x">`,
    // each a query or fragment to append to its URL. The suite runs the page
    // once for each and counts each run as a test of its own, the page
    // reading its query to decide what to show.
    std::vector<std::string> variants;
    std::vector<Link> links;
    std::vector<std::pair<std::string, FuzzyRange>> fuzzy; // keyed by the reference's URL, or "" for all
    bool reftest_wait = false;
};

std::string attribute_of(dom::Element const& element, char const* name)
{
    dom::Attr const* attribute = element.find_attribute(name);
    return attribute ? attribute->value : std::string();
}

// "[a-]b" → a range; "b" alone is exactly b.
std::optional<std::pair<long, long>> parse_range(std::string_view text)
{
    std::string const value = trimmed(text);
    std::size_t const dash = value.find('-');
    auto const number = [](std::string const& digits) -> std::optional<long> {
        std::string const clean = trimmed(digits);
        if (clean.empty())
            return std::nullopt;
        for (char const c : clean) {
            if (c < '0' || c > '9')
                return std::nullopt;
        }
        return std::stol(clean);
    };
    if (dash == std::string::npos) {
        std::optional<long> const single = number(value);
        if (!single)
            return std::nullopt;
        return std::pair<long, long> { *single, *single };
    }
    std::optional<long> const low = number(value.substr(0, dash));
    std::optional<long> const high = number(value.substr(dash + 1));
    if (!low || !high)
        return std::nullopt;
    return std::pair<long, long> { *low, *high };
}

// The manifest's fuzzy grammar: "[reference:]maxDifference=[a-]b;totalPixels=[c-]d",
// the names optional in that order.
std::optional<std::pair<std::string, FuzzyRange>> parse_fuzzy(std::string const& content,
    net::Url const& page_url)
{
    std::string key;
    std::string value = content;
    if (std::size_t const colon = content.rfind(':'); colon != std::string::npos) {
        std::optional<net::Url> const reference = net::parse_url(trimmed(content.substr(0, colon)), &page_url);
        if (!reference)
            return std::nullopt;
        key = reference->serialize();
        value = content.substr(colon + 1);
    }
    std::vector<std::string> const parts = split(value, ';');
    if (parts.size() != 2)
        return std::nullopt;
    std::optional<std::pair<long, long>> difference;
    std::optional<std::pair<long, long>> pixels;
    std::deque<std::pair<long, long>> positional;
    for (std::string const& part : parts) {
        std::string name;
        std::string range = part;
        if (std::size_t const equals = part.find('='); equals != std::string::npos) {
            name = trimmed(part.substr(0, equals));
            range = part.substr(equals + 1);
        }
        std::optional<std::pair<long, long>> const parsed = parse_range(range);
        if (!parsed)
            return std::nullopt;
        if (name.empty())
            positional.push_back(*parsed);
        else if (name == "maxDifference" && !difference)
            difference = *parsed;
        else if (name == "totalPixels" && !pixels)
            pixels = *parsed;
        else
            return std::nullopt;
    }
    if (!difference) {
        if (positional.empty())
            return std::nullopt;
        difference = positional.front();
        positional.pop_front();
    }
    if (!pixels) {
        if (positional.empty())
            return std::nullopt;
        pixels = positional.front();
        positional.pop_front();
    }
    FuzzyRange const fuzzy { difference->first, difference->second, pixels->first, pixels->second };
    return std::pair<std::string, FuzzyRange> { key, fuzzy };
}

void gather_info(dom::Node const& node, net::Url const& page_url, PageInfo& info)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_html("link")) {
            std::string const rel = lowercased(trimmed(attribute_of(element, "rel")));
            std::string const href = trimmed(attribute_of(element, "href"));
            if ((rel == "match" || rel == "mismatch") && !href.empty())
                info.links.push_back(Link { rel == "match", href });
        } else if (element.is_html("meta")) {
            std::string const name = lowercased(trimmed(attribute_of(element, "name")));
            if (name == "fuzzy") {
                if (auto fuzzy = parse_fuzzy(attribute_of(element, "content"), page_url))
                    info.fuzzy.push_back(std::move(*fuzzy));
            } else if (name == "variant") {
                info.variants.push_back(trimmed(attribute_of(element, "content")));
            }
        }
        if (element.parent() == &element.document()) {
            for (std::string const& token : split(attribute_of(element, "class"), ' ')) {
                if (token == "reftest-wait")
                    info.reftest_wait = true;
            }
        }
    }
    for (dom::Node const* child : node.children())
        gather_info(*child, page_url, info);
}

// The allowance for comparing this page with the reference: the entry
// keyed by that reference, else the unkeyed one, else none.
std::optional<FuzzyRange> fuzzy_for(PageInfo const& info, std::string const& reference_url)
{
    for (auto const& [key, range] : info.fuzzy) {
        if (key == reference_url)
            return range;
    }
    for (auto const& [key, range] : info.fuzzy) {
        if (key.empty())
            return range;
    }
    return std::nullopt;
}

// --- Rendering pages from the checkout -------------------------------------------------------

struct Rendered {
    std::shared_ptr<Bitmap const> bitmap;
    PageInfo info;
    net::Url url;
};

// How a crash test's page ended, when it ended at all.
struct CrashRun {
    bool still_waiting = false; // test-wait was never taken off the root
    bool script_stopped = false; // a script ran past the time a page is given
};

// What a crash test's process says with its exit code.
constexpr int crash_exit_passed = 0;
constexpr int crash_exit_waiting = 3;
constexpr int crash_exit_stopped = 4;
constexpr int crash_exit_missing = 5;

class Renderer {
public:
    explicit Renderer(std::filesystem::path root)
        : m_root(std::move(root))
    {
    }

    std::size_t renders = 0;

    // The checkout-relative path a URL names, when it names one inside it.
    std::optional<std::string> rel_path_for(net::Url const& url) const
    {
        if (url.scheme != "http" && url.scheme != "https")
            return std::nullopt;
        if (url.host != "web-platform.test" && !url.host.ends_with(".web-platform.test"))
            return std::nullopt;
        std::string path = percent_decode(url.serialize_path());
        if (path.empty() || path[0] != '/' || path.find("..") != std::string::npos)
            return std::nullopt;
        return path.substr(1);
    }

    // The file a page's name is read from: the name without the query or
    // fragment a variant runs it with.
    static std::string file_of(std::string const& rel)
    {
        return rel.substr(0, rel.find_first_of("?#"));
    }

    static std::optional<net::Url> url_for(std::string const& rel)
    {
        return net::parse_url(std::string(origin) + "/" + rel);
    }

    // The page rendered at the viewport, with what it declares; null when
    // the file is not there. Recent pages stay cached: references repeat.
    std::shared_ptr<Rendered const> render(std::string const& rel)
    {
        if (auto const it = m_cache.find(rel); it != m_cache.end())
            return it->second;
        std::shared_ptr<Rendered const> const rendered = render_uncached(rel);
        m_cache.emplace(rel, rendered);
        m_order.push_back(rel);
        while (m_order.size() > render_cache_size) {
            m_cache.erase(m_order.front());
            m_order.pop_front();
        }
        return rendered;
    }

    // A crash test run to its end in this process: loaded, scripted until
    // test-wait is gone, laid out and painted. The exit code its process
    // answers with; a crash never returns.
    int run_crash_test(std::string const& rel)
    {
        CrashRun run;
        if (!render_uncached(rel, &run))
            return crash_exit_missing;
        if (run.script_stopped)
            return crash_exit_stopped;
        return run.still_waiting ? crash_exit_waiting : crash_exit_passed;
    }

private:
    // The class a page keeps on its root while it is not ready: wptrunner
    // waits for a reference test's reftest-wait and a crash test's test-wait.
    static bool root_waits(dom::Document const& document, std::string_view wait_class)
    {
        for (dom::Node const* child : document.children()) {
            if (!child->is_element())
                continue;
            for (std::string const& token : split(attribute_of(static_cast<dom::Element const&>(*child), "class"), ' ')) {
                if (token == wait_class)
                    return true;
            }
            return false;
        }
        return false;
    }

    std::shared_ptr<Rendered const> render_uncached(std::string const& rel, CrashRun* crash = nullptr)
    {
        std::string_view const wait_class = crash ? "test-wait" : "reftest-wait";
        std::optional<net::Url> const url = url_for(rel);
        std::optional<std::string> const source = read_file(m_root / file_of(rel));
        if (!url || !source)
            return nullptr;
        if (std::getenv("SASHFOLD_WPT_TRACE"))
            std::cerr << "  render " << rel << "\n";
        ++renders;
        css::MediaContext const media { static_cast<float>(viewport_width),
            static_cast<float>(viewport_height) };
        auto const fetch_sheet = [&](net::Url const& target, std::string_view) -> std::optional<css::FetchedSheet> {
            std::optional<std::string> const bytes = read_url(target);
            if (!bytes)
                return std::nullopt;
            std::string const path = lowercased(target.serialize_path());
            return css::FetchedSheet { std::vector<std::uint8_t>(bytes->begin(), bytes->end()),
                path.ends_with(".css") ? "text/css" : "" };
        };
        // A page with a script element runs it, as wptrunner would: inline
        // and external classic scripts as the parser meets them, then the
        // timers on a virtual clock until none is pending, so a test that
        // waits on a timeout or an animation frame before it removes
        // reftest-wait gets to remove it; a page with only a load handler
        // in an attribute (<body onload=...>) runs that. Pages without
        // scripts skip the realm, which is most of the suite.
        auto document = std::make_unique<dom::Document>();
        std::unique_ptr<bindings::Realm> realm;
        bindings::LayoutOracle oracle(*document, *url, fetch_sheet, media);
        double script_clock = 0;
        std::unique_ptr<bindings::InputDriver> driver;
        if (std::string const lower = lowercased(*source);
            lower.find("<script") != std::string::npos || lower.find(":script") != std::string::npos
            || lower.find("onload") != std::string::npos || lower.find("autofocus") != std::string::npos) {
            bindings::HostHooks hooks;
            hooks.fetch_script = [this](net::Url const& target, net::RequestGuard const&) -> std::optional<std::string> {
                // The vendor's half of testdriver: the keys, the pointer and
                // the wheel a page asks for are carried out by the driver below.
                if (rel_path_for(target) == std::optional<std::string>("resources/testdriver-vendor.js"))
                    return "window.test_driver_internal.in_automation = true;\n"
                        + std::string(bindings::InputDriver::vendor_script()) + "\ndelete window.__sashfold_automation;\n";
                return read_url(target);
            };
            hooks.fetch_resource = [this](net::Url const& target, net::ResourceRequest const& request,
                                       net::RequestGuard const&) -> net::FetchResult {
                if (request.method != "GET")
                    return { std::nullopt, "the reftest runner serves files only" };
                std::optional<std::string> const text = read_url(target);
                if (!text)
                    return { std::nullopt, "not found" };
                net::FetchResponse response;
                response.status = 200;
                response.status_text = "OK";
                response.body.assign(text->begin(), text->end());
                response.final_url = target;
                return { std::move(response), "" };
            };
            hooks.now = [&script_clock] { return script_clock; };
            // A test makes no sound: a page's media plays into a device that
            // hears on the test's own clock. Without it a reference test with
            // a sound track opened the machine's speakers.
            hooks.open_audio = [&script_clock](platform::AudioFormat const& format, std::string&) {
                return platform::open_virtual_audio(format, [&script_clock] { return script_clock; });
            };
            auto const started = std::chrono::steady_clock::now();
            hooks.should_stop = [started, crash] {
                bool const stop = std::chrono::steady_clock::now() - started > std::chrono::seconds(5);
                if (stop && crash)
                    crash->script_stopped = true;
                return stop;
            };
            oracle.install(hooks);
            hooks.console = [rel](std::string_view level, std::string_view message) {
                if (std::getenv("SASHFOLD_WPT_TRACE"))
                    std::cerr << "    " << rel << " console." << level << ": " << message << "\n";
            };
            hooks.viewport_width = media.width;
            hooks.viewport_height = media.height;
            hooks.image_decodes = [](std::vector<std::uint8_t> const& bytes) { return ui::decode_image_bytes(bytes).has_value(); };
            // A frame's document gets a realm of its own, served by the rules
            // the frames are drawn by.
            hooks.frame_document = [this](dom::Element const& iframe, net::Url const& base,
                                       net::ContentSecurityPolicy* policy, std::vector<bindings::FrameAncestor> const& ancestors,
                                       std::optional<net::Url> const& target) {
                return ui::frame_document_for(iframe, base, policy, ancestors, target, frame_fetcher());
            };
            realm = std::make_unique<bindings::Realm>(*document, *url, std::move(hooks));
            oracle.set_realm(realm.get());
            bindings::InputDriver::Host driver_host;
            driver_host.wait = [&script_clock](double ms) { script_clock += ms; };
            driver_host.caret_at = [&oracle](float x, float y, dom::Node const* within) { return oracle.caret_at(x, y, within); };
            driver = std::make_unique<bindings::InputDriver>(*realm, std::move(driver_host));
            realm->install_automation([&driver](std::string_view command, dom::Node* node,
                                          std::string_view argument) -> std::optional<std::string> {
                return driver->command(command, node, argument);
            });
        }
        if (realm) {
            realm->parse_document(*source, content_type_for(rel));
        } else {
            xml::parse_document_of_type(*document, *source, content_type_for(rel));
            // No script and no clock: SMIL animations as they begin.
            svg::SmilTimeline::begin_still(*document);
        }
        if (realm) {
            realm->document_parsed();
            // (A turn of its own for the element that asks for the focus.)
            if (source->find("autofocus") != std::string::npos)
                realm->run_pending();
            auto const settle = [&] {
                for (int i = 0; i < 200; ++i) {
                    // The sheets a script put in the page, and the load
                    // events their elements are owed.
                    bool const heard = oracle.announce_sheets();
                    // The actions a page asked of the driver, a tick at a time
                    // between its tasks, for as long as the page says it is
                    // not ready: a page that does not wait is pictured as it
                    // loaded, before a driver's round trip could reach it.
                    if (driver->busy() && root_waits(*document, wait_class) && !realm->interpreter().terminated()) {
                        realm->run_pending();
                        driver->step();
                        continue;
                    }
                    if (!realm->has_pending_timers()) {
                        if (heard) {
                            realm->run_pending();
                            continue;
                        }
                        // The rendering opportunity a window gives a page once
                        // its scripts are done: styles and boxes brought up to
                        // date, which is what starts an animation or a
                        // transition no script has asked a style of.
                        oracle.ensure();
                        if (!realm->has_pending_timers())
                            break;
                        continue;
                    }
                    double const due = *realm->next_timer_due();
                    if (due > 20000)
                        break;
                    script_clock = std::max(script_clock, due);
                    realm->run_pending();
                }
            };
            settle();
            // wptrunner's reftest-wait protocol: once the page has loaded
            // and rendered with the class still on its root, the root is
            // sent a bubbling TestRendered event — the cue a test waits on
            // to change the page it drew — and the screenshot waits again.
            for (dom::Node* child : document->children()) {
                if (!child->is_element())
                    continue;
                if (root_waits(*document, wait_class)) {
                    realm->dispatch_event(child, "TestRendered", bindings::EventInit { .bubbles = true });
                    settle();
                }
                break;
            }
        }
        if (crash)
            crash->still_waiting = root_waits(*document, wait_class);
        auto rendered = std::make_shared<Rendered>();
        rendered->url = *url;
        gather_info(*document, *url, rendered->info); // after the scripts: reftest-wait may be gone
        auto const fetch_image = [&](net::Url const& target) -> std::optional<std::vector<std::uint8_t>> {
            std::optional<std::string> const bytes = read_url(target);
            if (!bytes)
                return std::nullopt;
            return std::vector<std::uint8_t>(bytes->begin(), bytes->end());
        };
        std::vector<css::SheetSource> const sheets
            = css::collect_stylesheets(*document, &*url, fetch_sheet, media);
        css::FontsOnDemand const fonts_on_demand(fetch_sheet);
        std::vector<text::PageFont> const fonts = fonts_on_demand.collect(sheets, media);
        text::FontManager::instance().set_page_fonts(fonts);
        // A URL in a style attribute is resolved against the document's
        // base, as the browser resolves it: without one an inline
        // background or marker picture was never fetched.
        net::Url const base = html::document_base_url(*document, *url);
        css::StyleSet style_set(sheets, media, &base);
        css::StyleMap styles = css::resolve_styles(*document, style_set);
        // The objects and embeds as the page's realm decided them; a page with no
        // script has no realm, and each is the replaced box it always was.
        layout::EmbeddedStates const embedded = realm ? bindings::embedded_states(*realm) : layout::EmbeddedStates {};
        layout::ImageMap images = ui::collect_images(*document, &*url, fetch_image, media, realm ? &embedded : nullptr);
        // What the page's videos and canvases show once its scripts are done.
        if (realm) {
            for (bindings::VideoFrame const& frame : realm->video_frames())
                images[frame.element] = layout::PageImage { frame.bitmap, 1 };
        }
        // The pictures the stylesheets ask for. The painter draws them from a
        // map of its own, and without it every background-image in the suite
        // is a blank box.
        layout::BackgroundImages backgrounds
            = ui::collect_background_images(styles, fetch_image, nullptr, nullptr, &*url);
        // Where the page's scripts left things scrolled: what follows an anchor
        // through a scroller is placed by it, and the page is shown from there.
        layout::ScrollOffset const page_scrolled = oracle.page_scroll();
        layout::LaidOutScrolls const laid_scrolls { &oracle.scrolls(), page_scrolled };
        layout::LayoutResult page = layout::layout_document(*document, styles,
            static_cast<float>(viewport_width), &images, nullptr, static_cast<float>(viewport_height), 1,
            realm ? &embedded : nullptr, &backgrounds, nullptr, &laid_scrolls);
        // Container queries answered against the boxes the layout made.
        layout::settle_containers(style_set, page, [&] {
            styles = css::resolve_styles(*document, style_set);
            backgrounds = ui::collect_background_images(styles, fetch_image, nullptr, nullptr, &*url);
            page = layout::layout_document(*document, styles, static_cast<float>(viewport_width), &images, nullptr,
                static_cast<float>(viewport_height), 1, realm ? &embedded : nullptr, &backgrounds, nullptr, &laid_scrolls);
        });
        // The boxes the page's scripts scrolled are shown where they left
        // them, and what sticks inside them is stuck again where they stand.
        layout::ScrollOffsets scrolled;
        layout::apply_scroll(page.root, oracle.scrolls(), scrolled);
        float const page_reach = page.viewport_overflow_y == css::Overflow::Clip
            ? 0.0f
            : std::max(0.0f, page.page_height - static_cast<float>(viewport_height));
        layout::ScrollOffset const page_at { std::clamp(page_scrolled.x, page.page_least_x, page.page_range_x),
            std::clamp(page_scrolled.y, 0.0f, page_reach) };
        if (!scrolled.empty() || page_at.x != 0 || page_at.y != 0) {
            layout::ScrollOffset at_origin;
            layout::apply_page_scroll(page, static_cast<float>(viewport_width), static_cast<float>(viewport_height),
                page_at, at_origin, &scrolled);
        }
        // The text a script left selected, as the page's ::selection asks.
        if (std::optional<bindings::Realm::SelectionPoints> const points = realm ? realm->selection() : std::nullopt) {
            // (Its cq units measure the containers as they were laid out.)
            (void)style_set.set_container_sizes(layout::container_sizes(page));
            layout::style_selection(page, { points->anchor, points->anchor_offset }, { points->focus, points->focus_offset },
                [&](dom::Element const& element) { return css::resolve_selection_style(element, style_set, styles); });
        }
        // The frames: one whose document has a realm is drawn from it.
        ui::draw_frames(*url, page, frame_fetcher(), 1.0f, nullptr, nullptr, realm.get());
        text::FontManager::instance().set_page_fonts(fonts);
        auto canvas = std::make_shared<Bitmap>(viewport_width, viewport_height, page.canvas_background);
        paint::paint_page(*canvas, page, -page_at.x, -page_at.y, &backgrounds);
        // SASHFOLD_WPT_HASHES=<file>: a line for every picture rendered, its
        // page and a hash of its bytes, so that two builds of the painter can
        // be held to the same pixels over the whole suite.
        if (char const* const hashes = std::getenv("SASHFOLD_WPT_HASHES")) {
            std::uint64_t hash = 14695981039346656037ull;
            for (std::uint8_t const byte : canvas->pixels())
                hash = (hash ^ byte) * 1099511628211ull;
            std::ofstream out(hashes, std::ios::app);
            out << rel << '\t' << std::hex << hash << '\n';
        }
        // SASHFOLD_GPU_COMPARE=<file>: the page played on the GPU too, and
        // held to this picture (GpuCompare.h).
        if (test::GpuCompare* const gpu = test::GpuCompare::instance())
            gpu->compare(rel, page, &backgrounds, *canvas);
        rendered->bitmap = std::move(canvas);
        return rendered;
    }

    // The frames' documents and what they fetch, from the same tree: a file a
    // frame's src names (markup by its extension), a data: URL, or its srcdoc.
    ui::FrameFetcher frame_fetcher() const
    {
        return [this](net::Url const& target, net::Url const&, net::ResourceKind kind,
                   net::RequestGuard const&, dom::Element const*) -> std::optional<ui::FrameResponse> {
            std::optional<std::string> const bytes = read_url(target);
            if (!bytes)
                return std::nullopt;
            std::string const path = lowercased(target.serialize_path());
            std::string type;
            if (path.ends_with(".css"))
                type = "text/css";
            else if (kind == net::ResourceKind::Subdocument || kind == net::ResourceKind::Object)
                type = content_type_for(path).empty() ? std::string("application/octet-stream") : content_type_for(path);
            return ui::FrameResponse { std::vector<std::uint8_t>(bytes->begin(), bytes->end()), type, target, {}, 200 };
        };
    }

    std::optional<std::string> read_url(net::Url const& target) const
    {
        // A data: URL carries its own bytes, as a browser reads them.
        if (target.scheme == "data") {
            std::optional<net::DataUrlPayload> const payload = net::parse_data_url(target);
            if (!payload)
                return std::nullopt;
            return std::string(payload->bytes.begin(), payload->bytes.end());
        }
        std::optional<std::string> const rel = rel_path_for(target);
        if (!rel)
            return std::nullopt;
        return read_file(m_root / *rel);
    }

    std::filesystem::path m_root;
    std::unordered_map<std::string, std::shared_ptr<Rendered const>> m_cache;
    std::deque<std::string> m_order;
};

// --- Comparison ---------------------------------------------------------------------------------

struct Difference {
    long max_channel = 0; // the largest difference in any color channel
    long pixels = 0; // how many pixels differ at all
};

// Over the color channels, as wptrunner compares (alpha is not looked at).
Difference compare(Bitmap const& a, Bitmap const& b)
{
    Difference difference;
    std::vector<std::uint8_t> const& pa = a.pixels();
    std::vector<std::uint8_t> const& pb = b.pixels();
    std::size_t const count = std::min(pa.size(), pb.size()) / 4;
    for (std::size_t i = 0; i < count; ++i) {
        long worst = 0;
        for (std::size_t channel = 0; channel < 3; ++channel) {
            long const delta = std::abs(static_cast<long>(pa[i * 4 + channel]) - static_cast<long>(pb[i * 4 + channel]));
            worst = std::max(worst, delta);
        }
        if (worst > 0) {
            ++difference.pixels;
            difference.max_channel = std::max(difference.max_channel, worst);
        }
    }
    return difference;
}

// wptrunner's check_pass, for one comparison.
bool equal_within(Difference const& difference, std::optional<FuzzyRange> const& fuzzy)
{
    if (!fuzzy
        || (fuzzy->min_difference == 0 && fuzzy->max_difference == 0 && fuzzy->min_pixels == 0
            && fuzzy->max_pixels == 0))
        return difference.pixels == 0 && difference.max_channel == 0;
    return (difference.pixels == 0 && fuzzy->min_pixels == 0)
        || (difference.max_channel == 0 && fuzzy->min_difference == 0)
        || (fuzzy->min_difference <= difference.max_channel && difference.max_channel <= fuzzy->max_difference
            && fuzzy->min_pixels <= difference.pixels && difference.pixels <= fuzzy->max_pixels);
}

struct Outcome {
    bool pass = false;
    std::string reason;
    std::shared_ptr<Bitmap const> left; // the last pair compared, for --dump
    std::shared_ptr<Bitmap const> right;
    std::string right_rel;
};

// The depth-first walk of the reference graph wptrunner performs: a test
// passes when some path of holding comparisons reaches a reference with
// no references of its own.
Outcome evaluate(Renderer& renderer, std::string const& test_rel)
{
    Outcome outcome;
    std::shared_ptr<Rendered const> const test = renderer.render(test_rel);
    if (!test) {
        outcome.reason = "unreadable";
        return outcome;
    }
    if (test->info.links.empty()) {
        outcome.reason = "no reference";
        return outcome;
    }
    struct Step {
        std::shared_ptr<Rendered const> left;
        std::string right_rel;
        bool match;
        int depth;
    };
    std::vector<Step> stack;
    // A variant's query goes onto the test's own references as well, as the
    // suite's manifest writes them: the reference reads it as the test does.
    std::string const variant = test_rel.substr(Renderer::file_of(test_rel).size());
    auto const push_links = [&](std::shared_ptr<Rendered const> const& left, int depth) {
        std::vector<Link> const& links = left->info.links;
        for (std::size_t i = links.size(); i-- > 0;) {
            std::optional<net::Url> const target = net::parse_url(links[i].href, &left->url);
            std::optional<std::string> rel = target ? renderer.rel_path_for(*target) : std::nullopt;
            if (rel && depth == 1)
                *rel += variant;
            stack.push_back(Step { left, rel.value_or(std::string()), links[i].match, depth });
        }
    };
    push_links(test, 1);
    while (!stack.empty()) {
        Step const step = stack.back();
        stack.pop_back();
        if (step.right_rel.empty()) {
            outcome.reason = "reference outside the checkout";
            continue;
        }
        std::shared_ptr<Rendered const> const right = renderer.render(step.right_rel);
        if (!right) {
            outcome.reason = "missing reference " + step.right_rel;
            continue;
        }
        Difference const difference = compare(*step.left->bitmap, *right->bitmap);
        // An allowance is keyed by the reference as the page names it,
        // without the variant the run added.
        std::string reference_url = right->url.serialize();
        if (step.depth == 1 && !variant.empty() && reference_url.ends_with(variant))
            reference_url.erase(reference_url.size() - variant.size());
        bool const equal = equal_within(difference, fuzzy_for(step.left->info, reference_url));
        outcome.left = step.left->bitmap;
        outcome.right = right->bitmap;
        outcome.right_rel = step.right_rel;
        if (step.match != equal) {
            outcome.reason = (step.match ? "differs from " : "matches ") + step.right_rel + " ("
                + std::to_string(difference.pixels) + " px, max " + std::to_string(difference.max_channel) + ")";
            continue;
        }
        if (right->info.links.empty() || step.depth >= max_chain_depth) {
            outcome.pass = true;
            outcome.reason.clear();
            return outcome;
        }
        push_links(right, step.depth + 1);
    }
    if (outcome.reason.empty())
        outcome.reason = "no reference held";
    return outcome;
}

// --- The run ---------------------------------------------------------------------------------------

struct DirectoryScore {
    std::string path;
    long passed = 0;
    long total = 0;
};

std::vector<std::string> read_lines(std::filesystem::path const& path)
{
    std::vector<std::string> lines;
    std::ifstream file(path);
    std::string line;
    while (std::getline(file, line)) {
        std::string const clean = trimmed(line);
        if (!clean.empty() && clean[0] != '#')
            lines.push_back(clean);
    }
    return lines;
}

std::string json_escaped(std::string const& text)
{
    std::string out;
    for (char const c : text) {
        if (c == '"' || c == '\\')
            out += '\\';
        out += c;
    }
    return out;
}

std::string html_escaped(std::string const& text)
{
    std::string out;
    for (char const c : text) {
        if (c == '&')
            out += "&amp;";
        else if (c == '<')
            out += "&lt;";
        else if (c == '>')
            out += "&gt;";
        else
            out += c;
    }
    return out;
}

std::string today()
{
    std::time_t const now = std::time(nullptr);
    char buffer[16] = {};
    if (std::strftime(buffer, sizeof buffer, "%Y-%m-%d", std::gmtime(&now)) == 0)
        return "";
    return buffer;
}

std::string percent_of(long passed, long total)
{
    if (total == 0)
        return "0.0%";
    char buffer[16] = {};
    std::snprintf(buffer, sizeof buffer, "%.1f%%", 100.0 * static_cast<double>(passed) / static_cast<double>(total));
    return buffer;
}

void write_json(std::filesystem::path const& path, std::vector<DirectoryScore> const& scores,
    long passed, long total, std::string const& revision)
{
    std::ofstream out(path, std::ios::binary);
    out << "{\n  \"revision\": \"" << json_escaped(revision) << "\",\n  \"date\": \"" << today()
        << "\",\n  \"viewport\": [" << viewport_width << ", " << viewport_height << "],\n  \"passed\": " << passed
        << ",\n  \"total\": " << total << ",\n  \"directories\": [\n";
    for (std::size_t i = 0; i < scores.size(); ++i) {
        out << "    { \"path\": \"" << json_escaped(scores[i].path) << "\", \"passed\": " << scores[i].passed
            << ", \"total\": " << scores[i].total << " }" << (i + 1 < scores.size() ? "," : "") << "\n";
    }
    out << "  ]\n}\n";
}

// The public page: the number, then a row per directory. Hand-written
// markup in the landing page's manner, no scripts.
void write_html(std::filesystem::path const& path, std::vector<DirectoryScore> const& scores,
    long passed, long total, std::string const& revision)
{
    std::ofstream out(path, std::ios::binary);
    out << "<!doctype html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
           "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
           "<title>Sashfold — Web Platform Tests</title>\n"
           "<meta name=\"description\" content=\"Sashfold's pass rate on the Web Platform Tests' reference tests and crash tests, by directory.\">\n"
           "<link rel=\"icon\" type=\"image/png\" href=\"icon-160.png\">\n"
           "<link rel=\"canonical\" href=\"https://sashfold.com/wpt.html\">\n"
           "<style>\n"
           "  :root { --bg: #f7f9fc; --panel: #ffffff; --ink: #16233c; --muted: #4e5d78; --navy: #16305e;\n"
           "          --blue: #1e63c4; --sky: #37b6e8; --accent: #f49c3c; --line: #d8e1ee; --code-bg: #eef3fa; }\n"
           "  @media (prefers-color-scheme: dark) {\n"
           "    :root { --bg: #0d1524; --panel: #131e33; --ink: #e6edf7; --muted: #9fb0c9; --navy: #a8c4ef;\n"
           "            --blue: #5b9bea; --sky: #4cc3ef; --accent: #f5aa55; --line: #24334f; --code-bg: #1a2740; }\n"
           "  }\n"
           "  * { box-sizing: border-box; }\n"
           "  body { margin: 0; background: var(--bg); color: var(--ink);\n"
           "         font: 17px/1.65 system-ui, \"Segoe UI\", Roboto, Helvetica, Arial, sans-serif; }\n"
           "  main { max-width: 880px; margin: 0 auto; padding: 0 20px 64px; }\n"
           "  a { color: var(--blue); }\n"
           "  a:hover { color: var(--sky); }\n"
           "  h1, h2 { color: var(--navy); line-height: 1.2; }\n"
           "  h1 { margin-top: 48px; }\n"
           "  code { font-family: ui-monospace, \"Cascadia Code\", Consolas, monospace; background: var(--code-bg);\n"
           "         padding: 1px 6px; border-radius: 4px; font-size: 0.92em; }\n"
           "  .stat { display: inline-block; background: var(--panel); border: 1px solid var(--line);\n"
           "          border-radius: 10px; padding: 14px 20px; margin: 8px 0 20px; }\n"
           "  .stat .big { font-size: 1.8rem; font-weight: 700; color: var(--blue); display: block; }\n"
           "  .stat .what { color: var(--muted); font-size: 0.92rem; }\n"
           "  table { border-collapse: collapse; width: 100%; margin: 20px 0; }\n"
           "  th, td { text-align: left; padding: 8px 10px; border-bottom: 1px solid var(--line); }\n"
           "  th { color: var(--muted); font-weight: 600; font-size: 0.92rem; }\n"
           "  td.num { text-align: right; font-variant-numeric: tabular-nums; white-space: nowrap; }\n"
           "  .bar { background: var(--code-bg); border-radius: 4px; height: 10px; width: 100%; min-width: 120px; }\n"
           "  .bar span { display: block; height: 10px; border-radius: 4px; background: var(--blue); }\n"
           "  p.muted { color: var(--muted); font-size: 0.95rem; }\n"
           "</style>\n</head>\n<body>\n<main>\n"
           "<p><a href=\"./\">← sashfold.com</a></p>\n"
           "<h1>Web Platform Tests</h1>\n"
           "<p>Sashfold's pass rate on the <em>reference tests</em> and <em>crash tests</em> of the "
           "<a href=\"https://github.com/web-platform-tests/wpt\">Web Platform Tests</a>. In a reference test, a test page "
           "and a reference page must render to the same pixels. "
           "Every test and every reference is rendered by Sashfold itself, headless, at the suite's 800×600 viewport, "
           "with the built-in face and the fonts the tests bring along. The comparison follows the suite's own rules "
           "(pixel-identical unless a test declares a fuzziness allowance; references may chain). A crash test is a page "
           "that once crashed a browser: it passes when Sashfold loads it, runs its scripts, lays it out and paints it "
           "without crashing or hanging.</p>\n";
    out << "<div class=\"stat\"><span class=\"big\">" << passed << " / " << total << "</span><span class=\"what\">reference and crash tests passing — "
        << percent_of(passed, total) << "</span></div>\n";
    out << "<table>\n<thead><tr><th>Directory</th><th></th><th>Passing</th><th>Rate</th></tr></thead>\n<tbody>\n";
    for (DirectoryScore const& score : scores) {
        int const width = score.total == 0 ? 0 : static_cast<int>(100 * score.passed / score.total);
        out << "<tr><td><code>" << html_escaped(score.path) << "</code></td><td><div class=\"bar\"><span style=\"width: "
            << width << "%\"></span></div></td><td class=\"num\">" << score.passed << " / " << score.total
            << "</td><td class=\"num\">" << percent_of(score.passed, score.total) << "</td></tr>\n";
    }
    out << "</tbody>\n</table>\n";
    out << "<p class=\"muted\">Scored " << today() << " against WPT revision <code>" << html_escaped(revision.substr(0, 12))
        << "</code>. The count is every reference test and crash test the suite's manifest rules find under these "
           "directories. The number is enforced in CI: a baseline names every passing test, and a test that stops "
           "passing fails the build. What the engine cannot do, it does not score.</p>\n"
           "</main>\n</body>\n</html>\n";
}

void usage(char const* program)
{
    std::cerr << "usage: " << program
              << " <wpt-checkout> <directories-file> <baseline-file> [--update] [--only <text>]\n"
                 "       [--json <file>] [--html <file>] [--revision <file>] [--dump <dir>] [--print <n>]\n"
                 "       [--accept-losses] [--jobs <n>]\n";
}

// The fonts every page of the suite is drawn with.
void install_fonts(std::filesystem::path const& root)
{
    text::FontManager::instance().set_system_fonts(false);
    // Ahem is the suite's measuring stick: an em square filled edge to edge,
    // an 800/200 ascent and descent per 1000 units, one em of advance for
    // every glyph. A test that names it without declaring it is written
    // against those numbers and expects it installed, which is how the
    // suite's own runner provisions it.
    std::filesystem::path const ahem = root / "fonts" / "Ahem.ttf";
    if (std::filesystem::exists(ahem)) {
        text::FontManager::instance().add_font_file(ahem.string());
    } else {
        std::cerr << "warning: " << ahem.string()
                  << " is missing; tests written against Ahem cannot be scored\n";
    }
    // The sans-serif is the proportional face in the suite's own fonts: pages
    // that ask for one are laid out for text narrower than the engine's
    // built-in face, whose every character is as wide as the next.
    for (std::string_view const name : { "Lato-Medium.ttf", "Lato-Bold.ttf" }) {
        if (std::filesystem::path const face = root / "fonts" / name; std::filesystem::exists(face))
            text::FontManager::instance().add_font_file(face.string(), "the suite's sans-serif");
    }
    text::FontManager::instance().set_generic_families("", "the suite's sans-serif", "");
}

// --- Crash tests: one process apiece ------------------------------------------------------------

// What a crash test's process does: the page run to its end, and the
// answer in the exit code. No core is kept of a crash here: the run would
// leave one for every failing test.
int crash_test_process(std::filesystem::path const& root, std::string const& rel)
{
#ifdef __linux__
    if (!std::getenv("SASHFOLD_WPT_TRACE"))
        prctl(PR_SET_DUMPABLE, 0);
#endif
    install_fonts(root);
    Renderer renderer(root);
    return renderer.run_crash_test(rel);
}

std::string crash_reason(int code)
{
    if (code == crash_exit_waiting)
        return "still waiting: test-wait was never removed";
    if (code == crash_exit_stopped)
        return "a script ran past its time";
    if (code == crash_exit_missing)
        return "the file could not be read";
    return "ended with exit code " + std::to_string(code);
}

#ifndef _WIN32
// Each crash test in a process of its own, a few at a time: the reason it
// failed, or an empty string for a pass. A process that outlives the
// deadline is ended and the test has timed out.
std::vector<std::string> run_crash_tests(std::filesystem::path const& program, std::filesystem::path const& root,
    std::vector<std::string> const& tests, int jobs)
{
    struct Child {
        pid_t pid;
        std::size_t index;
        std::chrono::steady_clock::time_point started;
    };
    std::chrono::seconds deadline(30);
    if (char const* const seconds = std::getenv("SASHFOLD_CRASH_TEST_SECONDS"); seconds && std::atoi(seconds) > 0)
        deadline = std::chrono::seconds(std::atoi(seconds));
    bool const trace = std::getenv("SASHFOLD_WPT_TRACE") != nullptr;
    std::vector<std::string> reasons(tests.size());
    std::vector<Child> running;
    std::size_t next = 0;
    std::string const program_text = program.string();
    std::string const root_text = root.string();
    while (next < tests.size() || !running.empty()) {
        while (next < tests.size() && static_cast<int>(running.size()) < jobs) {
            // Everything the child needs is made before the fork: between it
            // and the exec only calls that are safe there.
            char const* const arguments[] = { program_text.c_str(), root_text.c_str(), "-", "-",
                "--crash-test", tests[next].c_str(), nullptr };
            pid_t const pid = fork();
            if (pid == 0) {
#ifndef SASHFOLD_ADDRESS_SANITIZER
                // A page that grows without end stops at four gigabytes.
                struct rlimit const data { rlim_t { 4 } << 30, rlim_t { 4 } << 30 };
                setrlimit(RLIMIT_DATA, &data);
#endif
                if (!trace) {
                    int const null = open("/dev/null", O_WRONLY);
                    if (null >= 0) {
                        dup2(null, STDOUT_FILENO);
                        dup2(null, STDERR_FILENO);
                    }
                }
                execv(arguments[0], const_cast<char* const*>(arguments));
                _exit(127);
            }
            if (pid < 0) {
                reasons[next] = "no process could be started";
            } else {
                running.push_back(Child { pid, next, std::chrono::steady_clock::now() });
            }
            ++next;
        }
        bool ended = false;
        for (std::size_t i = 0; i < running.size();) {
            Child const child = running[i];
            int status = 0;
            pid_t const waited = waitpid(child.pid, &status, WNOHANG);
            if (waited == 0 && std::chrono::steady_clock::now() - child.started > deadline) {
                kill(child.pid, SIGKILL);
                waitpid(child.pid, &status, 0);
                reasons[child.index] = "timed out";
            } else if (waited == 0) {
                ++i;
                continue;
            } else if (waited != child.pid) {
                reasons[child.index] = "its process was lost";
            } else if (WIFSIGNALED(status)) {
                reasons[child.index] = "crashed: signal " + std::to_string(WTERMSIG(status));
            } else if (WEXITSTATUS(status) != crash_exit_passed) {
                reasons[child.index] = crash_reason(WEXITSTATUS(status));
            }
            running.erase(running.begin() + static_cast<std::ptrdiff_t>(i));
            ended = true;
        }
        if (!ended)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return reasons;
}
#else
// Where no process is forked the crash tests run in this one: a crash
// ends the run, which is a failure all the same.
std::vector<std::string> run_crash_tests(std::filesystem::path const&, std::filesystem::path const& root,
    std::vector<std::string> const& tests, int)
{
    std::vector<std::string> reasons(tests.size());
    Renderer renderer(root);
    for (std::size_t i = 0; i < tests.size(); ++i) {
        if (int const code = renderer.run_crash_test(tests[i]); code != crash_exit_passed)
            reasons[i] = crash_reason(code);
    }
    return reasons;
}
#endif

} // namespace

int main(int argc, char** argv)
{
    sashfold::tests::silence_this_process();
    if (argc < 4) {
        usage(argv[0]);
        return 2;
    }
    std::filesystem::path const root = argv[1];
    std::filesystem::path const directories_file = argv[2];
    std::filesystem::path const baseline_file = argv[3];
    // The process a crash test is run in (run_crash_tests starts it).
    if (argc == 6 && std::string_view(argv[4]) == "--crash-test")
        return crash_test_process(root, argv[5]);
    int jobs = static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 1u, 4u));
    bool update = false;
    bool accept_losses = false;
    std::string only;
    std::string json_path;
    std::string html_path;
    std::string revision_file;
    std::string dump_dir;
    int max_printed = 20;
    if (char const* env = std::getenv("SASHFOLD_PRINT_FAILURES"))
        max_printed = std::atoi(env);
    for (int i = 4; i < argc; ++i) {
        std::string const arg = argv[i];
        auto const value = [&](std::string& into) {
            if (i + 1 >= argc) {
                usage(argv[0]);
                std::exit(2);
            }
            into = argv[++i];
        };
        if (arg == "--update")
            update = true;
        else if (arg == "--only")
            value(only);
        else if (arg == "--json")
            value(json_path);
        else if (arg == "--html")
            value(html_path);
        else if (arg == "--revision")
            value(revision_file);
        else if (arg == "--dump")
            value(dump_dir);
        else if (arg == "--accept-losses")
            accept_losses = true;
        else if (arg == "--print") {
            std::string text;
            value(text);
            max_printed = std::atoi(text.c_str());
        } else if (arg == "--jobs") {
            std::string text;
            value(text);
            jobs = std::max(1, std::atoi(text.c_str()));
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    std::vector<std::string> const directories = read_lines(directories_file);
    if (directories.empty()) {
        std::cerr << "no directories listed in " << directories_file << "\n";
        return 2;
    }
    std::string revision;
    if (!revision_file.empty()) {
        std::vector<std::string> const lines = read_lines(revision_file);
        if (!lines.empty())
            revision = lines.front();
    }

    // The tests: the reftest candidates by the manifest's naming rules that
    // declare a reference. Every file is read once here; the parse waits
    // for the run.
    auto const started = std::chrono::steady_clock::now();
    std::vector<std::pair<std::string, std::size_t>> tests; // rel path, directory index
    std::vector<std::pair<std::string, std::size_t>> crash_tests;
    for (std::size_t d = 0; d < directories.size(); ++d) {
        std::filesystem::path const directory = root / directories[d];
        std::error_code error;
        if (!std::filesystem::is_directory(directory, error)) {
            std::cerr << "not a directory: " << directory.string() << " (run tools/wpt-fetch.sh)\n";
            return 2;
        }
        for (auto const& entry : std::filesystem::recursive_directory_iterator(directory, error)) {
            if (!entry.is_regular_file())
                continue;
            std::string const rel = entry.path().lexically_relative(root).generic_string();
            if (!only.empty() && rel.find(only) == std::string::npos)
                continue;
            if (is_crash_candidate(rel)) {
                crash_tests.emplace_back(rel, d);
                continue;
            }
            if (!is_test_candidate(rel))
                continue;
            std::optional<std::string> const source = read_file(entry.path());
            if (!source || source->find("match") == std::string::npos)
                continue; // no rel=match or rel=mismatch anywhere: not a reftest
            std::optional<net::Url> const url = Renderer::url_for(rel);
            if (!url)
                continue;
            PageInfo info;
            gather_info(*parse_for_info(*source, rel), *url, info);
            if (info.links.empty())
                continue;
            if (info.variants.empty())
                tests.emplace_back(rel, d);
            for (std::string const& variant : info.variants)
                tests.emplace_back(rel + variant, d);
        }
    }
    std::sort(tests.begin(), tests.end());
    std::sort(crash_tests.begin(), crash_tests.end());
    if (tests.empty() && crash_tests.empty()) {
        std::cerr << "no reference tests found\n";
        return 2;
    }
    auto const discovered = std::chrono::steady_clock::now();
    std::cout << tests.size() << " reference tests and " << crash_tests.size() << " crash tests under "
              << directories.size() << " directories ("
              << static_cast<long>(std::chrono::duration<double>(discovered - started).count()) << " s to find)\n";

    install_fonts(root);
    Renderer renderer(root);
    std::vector<DirectoryScore> scores;
    for (std::string const& directory : directories)
        scores.push_back(DirectoryScore { directory, 0, 0 });
    std::set<std::string> passing;
    std::vector<std::pair<std::string, std::string>> failures; // rel path, reason
    std::size_t done = 0;
    for (auto const& [rel, d] : tests) {
        Outcome const outcome = evaluate(renderer, rel);
        ++scores[d].total;
        if (outcome.pass) {
            ++scores[d].passed;
            passing.insert(rel);
        } else {
            failures.emplace_back(rel, outcome.reason);
            if (!dump_dir.empty() && outcome.left && outcome.right) {
                std::filesystem::path const dump(dump_dir);
                std::error_code error;
                std::filesystem::create_directories(dump, error);
                std::string name = rel;
                std::replace(name.begin(), name.end(), '/', '_');
                write_png((dump / (name + ".test.png")).string(), *outcome.left);
                write_png((dump / (name + ".ref.png")).string(), *outcome.right);
            }
        }
        if (++done % 1000 == 0)
            std::cerr << "  " << done << " / " << tests.size() << "\n";
    }
    // The crash tests, each in a process of its own.
    {
        std::vector<std::string> names;
        for (auto const& [rel, d] : crash_tests)
            names.push_back(rel);
        std::error_code error;
        std::filesystem::path program = std::filesystem::read_symlink("/proc/self/exe", error);
        if (error)
            program = argv[0];
        std::vector<std::string> const reasons = run_crash_tests(program, root, names, jobs);
        for (std::size_t i = 0; i < crash_tests.size(); ++i) {
            auto const& [rel, d] = crash_tests[i];
            ++scores[d].total;
            if (reasons[i].empty()) {
                ++scores[d].passed;
                passing.insert(rel);
            } else {
                failures.emplace_back(rel, reasons[i]);
            }
        }
    }
    auto const elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - discovered).count();

    long passed = 0;
    long total = 0;
    for (DirectoryScore const& score : scores) {
        std::printf("  %-28s %6ld / %6ld  %6s\n", score.path.c_str(), score.passed, score.total,
            percent_of(score.passed, score.total).c_str());
        passed += score.passed;
        total += score.total;
    }
    std::printf("  %-28s %6ld / %6ld  %6s\n", "TOTAL", passed, total, percent_of(passed, total).c_str());
    std::printf("%zu renders in %.1f s\n", renderer.renders, elapsed);

    int printed = 0;
    for (auto const& [rel, reason] : failures) {
        if (printed++ >= max_printed)
            break;
        std::cout << "FAIL " << rel << ": " << reason << "\n";
    }
    if (printed < static_cast<int>(failures.size()))
        std::cout << "(" << failures.size() - static_cast<std::size_t>(printed)
                  << " more failures; SASHFOLD_PRINT_FAILURES=n or --print n shows them)\n";

    if (!json_path.empty())
        write_json(json_path, scores, passed, total, revision);
    if (!html_path.empty())
        write_html(html_path, scores, passed, total, revision);

    // The baseline: every test that passed when it was last blessed. With
    // --only the run is partial, so the verdict is informational.
    std::set<std::string> const baseline = [&] {
        std::vector<std::string> const lines = read_lines(baseline_file);
        return std::set<std::string>(lines.begin(), lines.end());
    }();
    std::set<std::string> ran;
    for (auto const& [rel, d] : tests)
        ran.insert(rel);
    for (auto const& [rel, d] : crash_tests)
        ran.insert(rel);
    std::vector<std::string> regressions;
    std::vector<std::string> new_passes;
    for (std::string const& rel : baseline) {
        if (ran.contains(rel) && !passing.contains(rel))
            regressions.push_back(rel);
    }
    for (std::string const& rel : passing) {
        if (!baseline.contains(rel))
            new_passes.push_back(rel);
    }
    long gone = 0;
    for (std::string const& rel : baseline) {
        if (!ran.contains(rel))
            ++gone;
    }

    if (update) {
        if (!only.empty()) {
            std::cerr << "--update needs the whole run, not --only\n";
            return 2;
        }
        // A bless never drops a passing test unread: the losses are named,
        // and go only when accepted by name of the flag.
        if (!regressions.empty() && !accept_losses) {
            std::cerr << "REFUSED: --update would drop " << regressions.size()
                      << " test(s) that passed before; read them, and --accept-losses if they are to go:\n";
            for (std::string const& rel : regressions)
                std::cerr << "  lost " << rel << "\n";
            return 1;
        }
        for (std::string const& rel : new_passes)
            std::cout << "  won " << rel << "\n";
        for (std::string const& rel : regressions)
            std::cout << "  lost " << rel << "\n";
        std::ofstream out(baseline_file, std::ios::binary);
        out << "# WPT reference and crash tests passing (" << passed << " of " << total << ") at WPT revision "
            << (revision.empty() ? std::string("(unrecorded)") : revision) << ",\n"
            << "# viewport " << viewport_width << "x" << viewport_height
            << ". One test per line; a listed test that fails is a regression.\n"
            << "# Re-bless with: wpt_reftest <checkout> <directories> <this file> --update\n";
        for (std::string const& rel : passing)
            out << rel << "\n";
        std::cout << "blessed " << passing.size() << " passing tests into " << baseline_file.string() << "\n";
        return 0;
    }

    if (!only.empty()) {
        std::cout << "(partial run: the baseline is not enforced)\n";
        return 0;
    }
    if (!regressions.empty()) {
        std::cerr << "REGRESSION: " << regressions.size() << " test(s) in the baseline no longer pass:\n";
        for (std::string const& rel : regressions)
            std::cerr << "  " << rel << "\n";
        return 1;
    }
    if (gone > 0)
        std::cout << gone << " baseline test(s) are no longer in the checkout (a different revision?)\n";
    if (!new_passes.empty())
        std::cout << "RATCHET: " << new_passes.size() << " new pass(es) — bless them with --update\n";
    std::cout << "baseline held: " << (baseline.size() - static_cast<std::size_t>(gone)) << " tests still pass\n";
    return 0;
}
