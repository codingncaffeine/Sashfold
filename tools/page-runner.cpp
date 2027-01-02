// page_runner loads a browser engine's own page tests and prints what each
// page came to, in the form their expected results are kept in: the alerts
// and the console's messages as they came, then the text of the page. Such a
// page drives itself through `window.testRunner`, which is made here; what
// it needs that this program has not is said on the error stream. A build
// tool, never shipped.
//
//   page_runner <folder> <page>... [--also <address path>=<folder>]... [--seconds <n>]
//
// The folder is served as http://127.0.0.1:8000/, and as localhost and at
// port 8080 for a page that asks another origin; `--also` serves a second
// folder at a path of its own. A .php file is answered for the few that only
// say headers and text; any other has no answer. The clock is virtual.
//
// testRunner here: dumpAsText, waitUntilDone, notifyDone, and the script
// worlds — evaluateScriptInIsolatedWorld (and ...AndReturnValue) and
// setIsolatedWorldInfo, by which the page gives a world an origin and a
// policy of its own. eventSender clicks where the page says.
#include "bindings/LayoutOracle.h"
#include "bindings/Realm.h"
#include "core/Json.h"
#include "ext/Bus.h"
#include "net/Csp.h"
#include "net/DataUrl.h"
#include "net/Url.h"
#include "platform/Audio.h"
#include "text/FontManager.h"
#include "ui/Frames.h"
#include "ui/PageImages.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace sashfold;

namespace {

constexpr std::string_view site = "http://127.0.0.1:8000/";

constexpr std::string_view prelude = R"JS((function () {
    const ask = window.__sashfold_automation;
    delete window.__sashfold_automation;
    const quiet = {};
    for (const name of ["dumpAsText", "setDumpConsoleMessages", "setPopupBlockingEnabled", "dumpPingLoaderCallbacks", "clearAllDatabases",
        "overridePreference", "setCanOpenWindows", "setCloseRemainingWindowsWhenComplete", "dumpChildFrames", "dumpFrameLoadCallbacks"])
        quiet[name] = function () {};
    window.testRunner = new Proxy(Object.assign(quiet, {
        waitUntilDone() { ask("wait"); },
        notifyDone() { ask("done"); },
        setIsolatedWorldInfo(id, origin, policy) {
            ask("world-info", null, JSON.stringify([id, origin === null ? null : String(origin), policy === null || policy === undefined ? null : String(policy)]));
        },
        evaluateScriptInIsolatedWorld(id, source) { ask("world-run", null, JSON.stringify([id]) + "\n" + source); },
        evaluateScriptInIsolatedWorldAndReturnValue(id, source) {
            const answer = ask("world-value", null, JSON.stringify([id]) + "\n" + source);
            return answer === null ? undefined : JSON.parse(answer);
        },
    }), {
        get(target, name) {
            if (!(name in target) && typeof name === "string") {
                ask("missing", null, "testRunner." + name);
                target[name] = function () {};
            }
            return target[name];
        },
    });
    let x = 0, y = 0;
    window.eventSender = {
        mouseMoveTo(to_x, to_y) { x = to_x; y = to_y; },
        mouseDown() {},
        mouseUp() { ask("click", document.elementFromPoint(x, y)); },
    };
})();)JS";

struct Info {
    std::optional<std::string> origin;
    std::optional<std::string> policy;
};

class Site {
public:
    Site(std::filesystem::path folder, std::vector<std::pair<std::string, std::filesystem::path>> also)
        : m_folder(std::move(folder))
        , m_also(std::move(also))
    {
    }

    std::optional<ui::FrameResponse> serve(net::Url const& url) const
    {
        ui::FrameResponse answer;
        answer.url = url;
        if (url.scheme == "data") {
            std::optional<net::DataUrlPayload> payload = net::parse_data_url(url);
            if (!payload)
                return std::nullopt;
            answer.bytes = std::move(payload->bytes);
            answer.content_type = payload->mime_type;
            return answer;
        }
        std::string const host = url.has_host() ? url.serialize_host() : std::string();
        if (url.scheme != "http" || (host != "127.0.0.1" && host != "localhost"))
            return std::nullopt;
        std::string const path = url.serialize_path();
        if (path.find("..") != std::string::npos)
            return std::nullopt;
        std::string const query = url.query.value_or("");
        if (path.ends_with("/redirect.php")) {
            std::size_t const at = query.find("url=");
            if (at == std::string::npos)
                return std::nullopt;
            std::optional<net::Url> const to = net::parse_url(query.substr(at + 4, query.find('&', at) - at - 4), &url);
            return to ? serve(*to) : std::nullopt;
        }
        std::filesystem::path file = m_folder / path.substr(1);
        for (auto const& [prefix, folder] : m_also) {
            if (path.starts_with(prefix) && std::filesystem::is_regular_file(folder / path.substr(prefix.size())))
                file = folder / path.substr(prefix.size());
        }
        std::ifstream in(file, std::ios::binary);
        if (!in || !std::filesystem::is_regular_file(file))
            return std::nullopt;
        std::string text { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
        std::string const kind = file.extension().string();
        if (kind == ".php") {
            if (path.ends_with("/access_control_allow_origin.php")) {
                answer.headers.push_back({ "Access-Control-Allow-Origin", "*" });
                text = "Hello world";
                answer.content_type = "text/plain";
            } else {
                // (A page with one word of its address written into it.)
                std::string const mark = "<? echo $_GET[\"test\"] ?>";
                std::size_t const at = text.find(mark);
                if (at == std::string::npos) {
                    std::cerr << "page_runner: no answer for " << path << "\n";
                    return std::nullopt;
                }
                text.replace(at, mark.size(), query.starts_with("test=") ? query.substr(5) : "");
                answer.content_type = "text/html";
            }
        } else {
            answer.content_type = kind == ".js" ? "text/javascript" : kind == ".css" ? "text/css" : kind == ".png" ? "image/png"
                : kind == ".svg"                                                    ? "image/svg+xml"
                : kind == ".ttf"                                                    ? "font/ttf"
                : kind == ".txt"                                                    ? "text/plain"
                                                                                    : "text/html";
        }
        answer.bytes.assign(text.begin(), text.end());
        return answer;
    }

private:
    std::filesystem::path m_folder;
    std::vector<std::pair<std::string, std::filesystem::path>> m_also;
};

// The number before the first line's end, and what follows it: how the
// prelude sends a world's number with its script.
std::pair<std::string, std::string> parted(std::string_view argument)
{
    std::size_t const end = argument.find('\n');
    std::string_view const head = argument.substr(0, end);
    return { std::string(head.substr(1, head.size() - 2)), std::string(end == std::string_view::npos ? std::string_view() : argument.substr(end + 1)) };
}

bool run_page(Site const& pages, std::string const& name, std::chrono::seconds patience)
{
    std::optional<net::Url> const url = net::parse_url(std::string(site) + name);
    std::optional<ui::FrameResponse> const page = url ? pages.serve(*url) : std::nullopt;
    if (!page) {
        std::cerr << "page_runner: no page " << name << "\n";
        return false;
    }
    auto const started = std::chrono::steady_clock::now();
    css::MediaContext const media { 800, 600 };
    auto document = std::make_unique<dom::Document>();
    bindings::LayoutOracle oracle(*document, *url,
        [&](net::Url const& target, std::string_view) -> std::optional<css::FetchedSheet> {
            std::optional<ui::FrameResponse> answer = pages.serve(target);
            if (!answer)
                return std::nullopt;
            return css::FetchedSheet { std::move(answer->bytes), answer->content_type };
        },
        media);
    double clock = 0;
    bool waits = false;
    bool done = false;
    std::map<std::string, Info> infos;
    net::ContentSecurityPolicy policy(*url);
    ui::FrameFetcher const frames = [&](net::Url const& target, net::Url const&, net::ResourceKind, net::RequestGuard const& guard,
                                        dom::Element const*) -> std::optional<ui::FrameResponse> {
        if (guard.refusal && guard.refusal(target, false))
            return std::nullopt;
        return pages.serve(target);
    };

    // A world of the page's over one of its documents, as its info says at
    // the time it is run in.
    std::function<bindings::Realm&(bindings::Realm&, std::string const&)> world_of;
    world_of = [&](bindings::Realm& over, std::string const& id) -> bindings::Realm& {
        bindings::Realm& world = over.world("isolated " + id, [&] {
            bindings::HostHooks hooks = over.hooks();
            hooks.before_scripts = nullptr;
            hooks.content_loaded = nullptr;
            hooks.world_over = [&world_of, id](bindings::Realm& reached) { return &world_of(reached, id); };
            return hooks;
        });
        Info const& info = infos[id];
        world.hooks().policy = info.policy ? nullptr : over.hooks().policy;
        world.hooks().world_policy = nullptr;
        if (info.policy) {
            world.hooks().world_policy = std::make_shared<net::ContentSecurityPolicy>(
                net::parse_url(info.origin.value_or(std::string(site))).value_or(*url));
            if (!info.policy->empty())
                world.hooks().world_policy->add_header(*info.policy, false);
        }
        return world;
    };
    auto const dress = [&](bindings::Realm& realm) {
        realm.install_automation([&, over = &realm](std::string_view command, dom::Node* node, std::string_view argument) -> std::optional<std::string> {
            if (command == "wait") {
                waits = true;
            } else if (command == "done") {
                done = true;
            } else if (command == "missing") {
                std::cerr << "page_runner: " << name << " asks for " << argument << "\n";
            } else if (command == "click") {
                bindings::MouseInit press;
                press.buttons = 1;
                if (node && over->dispatch_mouse_event(*node, "mousedown", press)) {
                    over->dispatch_mouse_event(*node, "mouseup", {});
                    over->dispatch_mouse_event(*node, "click", {});
                }
            } else if (command == "world-info") {
                std::optional<JsonValue> const told = JsonValue::parse(argument);
                if (told && told->is_array() && told->as_array().size() == 3) {
                    JsonValue::Array const& parts = told->as_array();
                    Info& info = infos[std::to_string(static_cast<long long>(parts[0].as_number()))];
                    info.origin = parts[1].is_string() ? std::optional<std::string>(parts[1].as_string()) : std::nullopt;
                    info.policy = parts[2].is_string() ? std::optional<std::string>(parts[2].as_string()) : std::nullopt;
                }
            } else if (command == "world-run") {
                auto const [id, source] = parted(argument);
                world_of(*over, id).run(source, "isolated world " + id);
            } else if (command == "world-value") {
                auto const [id, source] = parted(argument);
                js::Value const value = world_of(*over, id).run(source, "isolated world " + id).value;
                // (Plain values are all the pages ask for.)
                if (value.is_undefined())
                    return std::nullopt;
                if (value.is_boolean())
                    return std::string(value.as_boolean() ? "true" : "false");
                std::optional<js::JsString*> const text = over->interpreter().to_string(value);
                return text ? std::optional<std::string>(ext::json_quoted((*text)->to_utf8())) : std::nullopt;
            }
            return std::nullopt;
        });
        realm.run(prelude, "page_runner");
    };

    bindings::HostHooks hooks;
    hooks.storage_partition = name;
    hooks.policy = &policy;
    hooks.now = [&clock] { return clock; };
    hooks.should_stop = [&] { return std::chrono::steady_clock::now() - started > patience; };
    hooks.user_activation = [] { return false; };
    hooks.open_audio = [&clock](platform::AudioFormat const& format, std::string&) { return platform::open_virtual_audio(format, [&clock] { return clock; }); };
    hooks.fetch_script = [&](net::Url const& target, net::RequestGuard const& guard) -> std::optional<std::string> {
        if (guard.refusal && guard.refusal(target, false))
            return std::nullopt;
        std::optional<ui::FrameResponse> const answer = pages.serve(target);
        return answer ? std::optional<std::string>(std::string(answer->bytes.begin(), answer->bytes.end())) : std::nullopt;
    };
    hooks.fetch_resource = [&](net::Url const& target, net::ResourceRequest const&, net::RequestGuard const& guard) -> net::FetchResult {
        if (std::optional<std::string> const why = guard.refusal ? guard.refusal(target, false) : std::nullopt)
            return { std::nullopt, *why };
        std::optional<ui::FrameResponse> answer = pages.serve(target);
        if (!answer)
            return { std::nullopt, "not found" };
        // Where a redirect led is judged as well.
        if (std::optional<std::string> const why = guard.refusal && answer->url.serialize() != target.serialize() ? guard.refusal(answer->url, true) : std::nullopt)
            return { std::nullopt, *why };
        net::FetchResponse response;
        response.status = 200;
        response.status_text = "OK";
        response.headers = std::move(answer->headers);
        response.headers.push_back({ "Content-Type", answer->content_type });
        response.body = std::move(answer->bytes);
        response.final_url = answer->url;
        return { std::move(response), "" };
    };
    hooks.frame_document = [&](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* over,
                               std::vector<bindings::FrameAncestor> const& ancestors, std::optional<net::Url> const& target) {
        return ui::frame_document_for(iframe, base, over, ancestors, target, frames);
    };
    hooks.frame_point = [&](bindings::Realm& frame, dom::Element const&, bindings::FramePoint point) {
        if (point == bindings::FramePoint::Start)
            dress(frame);
    };
    hooks.dialog = [](bindings::HostHooks::DialogKind kind, std::string const& message, std::string const&) {
        std::cout << (kind == bindings::HostHooks::DialogKind::Alert ? "ALERT: " : "CONFIRM: ") << message << "\n";
        return bindings::HostHooks::DialogAnswer { true, {} };
    };
    hooks.console = [](std::string_view level, std::string_view message) {
        std::cout << (level == "error" ? "CONSOLE ERROR: " : level == "warn" ? "CONSOLE WARNING: " : "CONSOLE MESSAGE: ") << message << "\n";
    };
    std::map<std::string, bindings::StorageArea> local;
    std::map<std::string, bindings::StorageArea> session;
    hooks.local_storage = [&local](std::string const& origin) { return &local[origin]; };
    hooks.session_storage = [&session](std::string const& origin) { return &session[origin]; };
    hooks.open_window = [](net::Url const& to, std::string const&, std::shared_ptr<bindings::OpenerLink>, std::shared_ptr<net::PostedForm const> const&) {
        std::cout << "WINDOW: " << to.serialize() << "\n";
    };
    hooks.viewport_width = media.width;
    hooks.viewport_height = media.height;
    hooks.image_decodes = [](std::vector<std::uint8_t> const& bytes) { return ui::decode_image_bytes(bytes).has_value(); };
    oracle.set_policy(&policy);
    oracle.install(hooks);

    auto realm = std::make_unique<bindings::Realm>(*document, *url, std::move(hooks));
    oracle.set_realm(realm.get());
    dress(*realm);
    realm->parse_document(std::string_view(reinterpret_cast<char const*>(page->bytes.data()), page->bytes.size()), page->content_type);
    realm->document_parsed();
    bool stopped = false;
    while (!(waits && done)) {
        stopped = std::chrono::steady_clock::now() - started > patience || realm->interpreter().terminated();
        if (stopped)
            break;
        if (realm->run_pending() || oracle.announce_sheets())
            continue;
        std::optional<double> const due = realm->next_timer_due();
        if (!due || *due > 30000)
            break;
        clock = std::max(clock, *due);
    }
    if (stopped || (waits && !done))
        std::cout << (stopped ? "TIMEOUT\n" : "NEVER DONE\n");
    // The page's text, as a reader would copy it.
    realm->run_injected({ { "document.body ? document.body.innerText : ''", "text" } }, false, false, [](std::string const& result, std::string const&) {
        if (std::optional<JsonValue> const text = JsonValue::parse(result); text && text->is_string())
            std::cout << text->as_string() << "\n";
    });
    realm.reset();
    return true;
}

}

int main(int argc, char** argv)
{
    std::filesystem::path folder;
    std::vector<std::string> names;
    std::vector<std::pair<std::string, std::filesystem::path>> also;
    std::chrono::seconds patience { 10 };
    for (int i = 1; i < argc; ++i) {
        std::string const argument = argv[i];
        if (argument == "--also" && i + 1 < argc) {
            std::string const both = argv[++i];
            std::size_t const at = both.find('=');
            if (at != std::string::npos)
                also.emplace_back(both.substr(0, at), both.substr(at + 1));
        } else if (argument == "--seconds" && i + 1 < argc) {
            patience = std::chrono::seconds(std::max(1, std::atoi(argv[++i])));
        } else if (folder.empty()) {
            folder = argument;
        } else {
            names.push_back(argument);
        }
    }
    if (names.empty()) {
        std::cerr << "usage: page_runner <folder> <page>... [--also <address path>=<folder>]... [--seconds <n>]\n";
        return 2;
    }
    text::FontManager::instance().set_system_fonts(false);
    Site const pages(folder, also);
    bool all = true;
    for (std::string const& name : names) {
        if (names.size() > 1)
            std::cout << "=== " << name << "\n";
        all = run_page(pages, name, patience) && all;
    }
    return all ? 0 : 1;
}
