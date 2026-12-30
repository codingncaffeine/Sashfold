// The Khronos WebGL conformance suite, run headless and scored.
//
//   webgl_conformance <WebGL checkout> <baseline file> [--suite conformance|conformance2]
//       [--only <text>] [--shard <i>/<n>] [--jobs <n>] [--deadline <seconds>] [--update]
//       [--accept-losses] [--failures <file>] [--messages <n>] [--print <n>] [--trace]
//
// The suite's pages (sdk/tests/conformance for WebGL 1.0.x, conformance2
// for 2.0.x, as their 00_test_list.txt files name them) are each loaded in
// a realm of their own, served from the checkout as from one origin. A
// page reports through js-test-pre.js, which tells a harness in its parent
// window of every assertion and of its end: here that harness is put on
// the page's own window before the page is parsed, and what it is told
// goes out through the console under a marker.
//
// The score is by assertion, for each file: how many of its assertions
// passed, and whether the file finished with none failed. The baseline
// names every file run with those two things, and only grows: a file that
// passed and no longer does, or passes fewer assertions than it did, is a
// regression. A run of part of the suite (--only, --shard) is held to the
// files it ran, and --update writes only those.
//
// The checkout is not in the tree: without one this says so and passes.

#include "bindings/LayoutOracle.h"
#include "bindings/Realm.h"
#include "css/Stylesheets.h"
#include "dom/Dom.h"
#include "gpu/gl/Gpu.h"
#include "html/TreeBuilder.h"
#include "net/DataUrl.h"
#include "net/Url.h"
#include "platform/Audio.h"
#include "ui/PageImages.h"
#include "silence.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace sashfold;

namespace {

constexpr std::string_view origin = "https://webgl.test";
constexpr std::string_view marker = "__sashfold_webgl\n";
constexpr int max_pumps = 200000;

// Layout runs on the process's one font manager, so the pages' layout
// questions take turns; their scripts run side by side.
std::mutex layout_mutex;

// What stands for the suite's own harness page: js-test-pre.js looks for
// it on the parent window, which for a page loaded alone is its own.
constexpr std::string_view harness_script = R"JS(
window.webglTestHarness = {
    reportResults: function (url, success, message, skipped) {
        console.log("__sashfold_webgl\n" + (skipped ? "S" : success ? "P" : "F") + message);
    },
    notifyFinished: function (url) {
        console.log("__sashfold_webgl\nD");
    }
};
)JS";

std::optional<std::string> read_file(std::filesystem::path const& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return std::nullopt;
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

std::string content_type_for(std::string const& path)
{
    auto const ends = [&](std::string_view suffix) { return path.ends_with(suffix); };
    if (ends(".html") || ends(".htm"))
        return "text/html";
    if (ends(".js"))
        return "text/javascript";
    if (ends(".css"))
        return "text/css";
    if (ends(".json"))
        return "application/json";
    if (ends(".png"))
        return "image/png";
    if (ends(".gif"))
        return "image/gif";
    if (ends(".jpg") || ends(".jpeg"))
        return "image/jpeg";
    if (ends(".bmp"))
        return "image/bmp";
    if (ends(".svg"))
        return "image/svg+xml";
    if (ends(".mp4"))
        return "video/mp4";
    if (ends(".webm"))
        return "video/webm";
    if (ends(".wasm"))
        return "application/wasm";
    return "text/plain";
}

std::string percent_decode(std::string_view text)
{
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size() + 0 && std::isxdigit(static_cast<unsigned char>(text[i + 1]))
            && std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
            out += static_cast<char>(std::stoi(std::string(text.substr(i + 1, 2)), nullptr, 16));
            i += 2;
        } else {
            out += text[i];
        }
    }
    return out;
}

// The checkout, served as one origin.
struct Served {
    std::string body;
    std::string content_type;
};

std::optional<Served> serve(std::filesystem::path const& root, net::Url const& url)
{
    if (url.scheme != "https" || url.host != "webgl.test")
        return std::nullopt;
    std::string const path = percent_decode(url.serialize_path());
    if (path.empty() || path[0] != '/' || path.find("..") != std::string::npos)
        return std::nullopt;
    std::optional<std::string> body = read_file(root / path.substr(1));
    if (!body)
        return std::nullopt;
    return Served { std::move(*body), content_type_for(path) };
}

// --- The suite's lists ----------------------------------------------------------------

std::vector<int> version_numbers(std::string_view text)
{
    std::vector<int> numbers;
    int value = 0;
    bool any = false;
    for (char const c : text) {
        if (c >= '0' && c <= '9') {
            value = value * 10 + (c - '0');
            any = true;
        } else {
            if (any)
                numbers.push_back(value);
            value = 0;
            any = false;
        }
    }
    if (any)
        numbers.push_back(value);
    return numbers;
}

// The pages a list names for a version of WebGL, with the lists it names
// followed: a line is a page or a list, after any --min-version or
// --max-version that keeps it to some versions.
void read_list(std::filesystem::path const& root, std::string const& list, std::vector<int> const& version, std::vector<std::string>& out)
{
    std::optional<std::string> const text = read_file(root / list);
    if (!text)
        return;
    std::string const folder = list.substr(0, list.rfind('/') + 1);
    std::istringstream lines(*text);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string word;
        bool wanted = true;
        std::string name;
        while (words >> word) {
            if (word.starts_with("#") || word.starts_with("//"))
                break;
            if (word == "--min-version" || word == "--max-version") {
                std::string limit;
                words >> limit;
                std::vector<int> const numbers = version_numbers(limit);
                if (word == "--min-version" ? version < numbers : version > numbers)
                    wanted = false;
                continue;
            }
            if (word.starts_with("--")) {
                // --slow and the like say nothing of which pages there are.
                continue;
            }
            name = word;
            break;
        }
        if (name.empty() || !wanted)
            continue;
        if (name.ends_with(".txt"))
            read_list(root, folder + name, version, out);
        else
            out.push_back(folder + name);
    }
}

// --- One page -------------------------------------------------------------------------

struct PageResult {
    long passed = 0;
    long failed = 0;
    long skipped = 0;
    bool finished = false;
    bool deadline = false;
    std::vector<std::string> failures; // the first few assertions that failed
    std::string note; // why it did not finish, an error the page did not catch
    double seconds = 0;

    bool passes() const { return finished && failed == 0; }
};

PageResult run_page(std::filesystem::path const& root, std::string const& path, std::chrono::seconds deadline, bool trace)
{
    PageResult result;
    auto const started = std::chrono::steady_clock::now();
    std::optional<net::Url> const url = net::parse_url(std::string(origin) + "/" + path);
    std::optional<Served> const page = url ? serve(root, *url) : std::nullopt;
    if (!page) {
        result.note = "the page is not in the checkout";
        return result;
    }
    if (trace)
        std::cerr << "  run " << path << "\n";
    css::MediaContext const media { 800.0f, 600.0f };
    auto const fetch_sheet = [&](net::Url const& target, std::string_view) -> std::optional<css::FetchedSheet> {
        if (target.scheme == "data") {
            std::optional<net::DataUrlPayload> payload = net::parse_data_url(target);
            if (!payload)
                return std::nullopt;
            return css::FetchedSheet { std::move(payload->bytes), payload->mime_type, nullptr };
        }
        std::optional<Served> const served = serve(root, target);
        if (!served)
            return std::nullopt;
        return css::FetchedSheet { std::vector<std::uint8_t>(served->body.begin(), served->body.end()), served->content_type, nullptr };
    };
    auto document = std::make_unique<dom::Document>();
    bindings::LayoutOracle oracle(*document, *url, fetch_sheet, media);
    double clock = 0;
    bool stopped = false;
    bindings::HostHooks hooks;
    hooks.fetch_script = [&](net::Url const& target, net::RequestGuard const&) -> std::optional<std::string> {
        std::optional<Served> served = serve(root, target);
        if (!served)
            return std::nullopt;
        return std::move(served->body);
    };
    hooks.fetch_resource = [&](net::Url const& target, net::ResourceRequest const& request, net::RequestGuard const&) -> net::FetchResult {
        if (request.method != "GET" && request.method != "HEAD")
            return { std::nullopt, "the runner serves files only" };
        net::FetchResponse response;
        response.status = 200;
        response.status_text = "OK";
        response.final_url = target;
        if (target.scheme == "data") {
            std::optional<net::DataUrlPayload> payload = net::parse_data_url(target);
            if (!payload)
                return { std::nullopt, "a data: URL that does not parse" };
            response.headers.push_back({ "Content-Type", payload->mime_type });
            response.body = std::move(payload->bytes);
            return { std::move(response), "" };
        }
        std::optional<Served> const served = serve(root, target);
        if (!served)
            return { std::nullopt, "not found" };
        response.headers.push_back({ "Content-Type", served->content_type });
        if (request.method == "GET")
            response.body.assign(served->body.begin(), served->body.end());
        return { std::move(response), "" };
    };
    hooks.now = [&clock] { return clock; };
    hooks.open_audio = [&clock](platform::AudioFormat const& format, std::string&) {
        return platform::open_virtual_audio(format, [&clock] { return clock; });
    };
    hooks.should_stop = [&] {
        if (std::chrono::steady_clock::now() - started > deadline)
            stopped = true;
        return stopped;
    };
    oracle.install(hooks);
    if (hooks.layout_box) {
        hooks.layout_box = [inner = std::move(hooks.layout_box)](dom::Element const& element) {
            std::lock_guard<std::mutex> const lock(layout_mutex);
            return inner(element);
        };
    }
    if (hooks.computed_style) {
        hooks.computed_style = [inner = std::move(hooks.computed_style)](dom::Element const& element) {
            std::lock_guard<std::mutex> const lock(layout_mutex);
            return inner(element);
        };
    }
    if (hooks.with_fonts) {
        hooks.with_fonts = [inner = std::move(hooks.with_fonts)](std::function<void()> const& use) {
            std::lock_guard<std::mutex> const lock(layout_mutex);
            inner(use);
        };
    }
    hooks.console = [&](std::string_view level, std::string_view message) {
        if (level == "log" && message.starts_with(marker)) {
            std::string_view const told = message.substr(marker.size());
            if (told.empty())
                return;
            switch (told[0]) {
            case 'P':
                ++result.passed;
                break;
            case 'F':
                ++result.failed;
                if (result.failures.size() < 12)
                    result.failures.emplace_back(told.substr(1, 300));
                break;
            case 'S':
                ++result.skipped;
                break;
            case 'D':
                result.finished = true;
                break;
            default:
                break;
            }
            return;
        }
        if (trace)
            std::cerr << "    " << path << " console." << level << ": " << message.substr(0, 400) << "\n";
        if (level == "error" && result.note.empty())
            result.note = std::string(message.substr(0, 300));
    };
    hooks.viewport_width = media.width;
    hooks.viewport_height = media.height;
    hooks.user_agent = "Mozilla/5.0 (X11; Linux x86_64) Sashfold/0.0 webgl-conformance";
    hooks.image_decodes = [](std::vector<std::uint8_t> const& bytes) { return ui::decode_image_bytes(bytes).has_value(); };
    auto realm = std::make_unique<bindings::Realm>(*document, *url, std::move(hooks));
    oracle.set_realm(realm.get());
    realm->run(harness_script, "<harness>");
    html::parse_document_bytes_into(*document, page->body, realm.get());
    realm->document_parsed();
    // The event loop on a virtual clock: tasks and due timers and the
    // frames a page asks for, then the clock moved to what comes next,
    // until the page says it is done, nothing is pending, or the deadline
    // passes. After each turn the canvases are shown, as a compositor
    // would take them: a drawing buffer that is not preserved is cleared.
    for (int pump = 0; pump < max_pumps && !result.finished && !stopped; ++pump) {
        bool const ran = realm->run_pending();
        if (result.finished || stopped || realm->interpreter().terminated())
            break;
        realm->video_frames();
        if (std::chrono::steady_clock::now() - started > deadline) {
            stopped = true;
            break;
        }
        if (ran)
            continue;
        // Pictures are decoded on threads of their own, in real time: those
        // due are waited for before the page's clock jumps past them.
        realm->settle_video(2000);
        std::optional<double> const due = realm->next_timer_due();
        if (!due)
            break;
        clock = std::max(clock, *due);
    }
    if (!result.finished) {
        result.deadline = stopped || realm->interpreter().terminated();
        if (result.note.empty())
            result.note = result.deadline ? "the deadline passed before the page finished" : "the page never finished: nothing left to run";
    }
    realm.reset();
    result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    if (trace)
        std::cerr << "  done " << path << " " << result.seconds << " s\n";
    return result;
}

std::string percent_of(long part, long whole)
{
    if (whole == 0)
        return "-";
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.1f%%", 100.0 * static_cast<double>(part) / static_cast<double>(whole));
    return buffer;
}

// A failure's words with its numbers taken out, so that the same fault at
// different values counts as one.
std::string normalized(std::string_view message)
{
    std::string out;
    bool in_number = false;
    for (char const c : message.substr(0, 160)) {
        if ((c >= '0' && c <= '9') || (in_number && (c == '.' || c == ','))) {
            if (!in_number)
                out += 'N';
            in_number = true;
        } else {
            in_number = false;
            out += c == '\n' || c == '\t' ? ' ' : c;
        }
    }
    return out;
}

struct Baseline {
    long passed = 0;
    bool whole = false;
};

void usage(char const* program)
{
    std::cerr << "usage: " << program
              << " <WebGL checkout> <baseline file> [--suite conformance|conformance2] [--only <text>] [--shard <i>/<n>]\n"
                 "       [--jobs <n>] [--deadline <seconds>] [--update] [--accept-losses] [--failures <file>] [--messages <n>]\n"
                 "       [--print <n>] [--trace]\n";
}

}

int main(int argc, char** argv)
{
    sashfold::tests::silence_this_process();
    if (argc < 3) {
        usage(argv[0]);
        return 2;
    }
    std::filesystem::path const root = argv[1];
    std::filesystem::path const baseline_path = argv[2];
    std::string suite = "conformance";
    std::string only;
    std::string failures_path;
    int jobs = 4;
    int shard = 0;
    int shards = 1;
    int deadline_seconds = 20;
    int messages = 0;
    int print = 20;
    bool update = false;
    bool accept_losses = false;
    bool trace = false;
    for (int i = 3; i < argc; ++i) {
        std::string const arg = argv[i];
        auto const value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (arg == "--suite")
            suite = value();
        else if (arg == "--only")
            only = value();
        else if (arg == "--failures")
            failures_path = value();
        else if (arg == "--jobs")
            jobs = std::max(1, std::atoi(value().c_str()));
        else if (arg == "--deadline")
            deadline_seconds = std::max(1, std::atoi(value().c_str()));
        else if (arg == "--messages")
            messages = std::atoi(value().c_str());
        else if (arg == "--print")
            print = std::atoi(value().c_str());
        else if (arg == "--shard") {
            std::string const text = value();
            std::size_t const slash = text.find('/');
            shard = std::atoi(text.c_str());
            shards = slash == std::string::npos ? 1 : std::max(1, std::atoi(text.c_str() + slash + 1));
        } else if (arg == "--update")
            update = true;
        else if (arg == "--accept-losses")
            accept_losses = true;
        else if (arg == "--trace")
            trace = true;
        else {
            usage(argv[0]);
            return 2;
        }
    }
    std::string const base = "sdk/tests/" + suite + "/";
    if (!std::filesystem::exists(root / base / "00_test_list.txt")) {
        std::cout << "SKIP webgl conformance: no checkout of the suite at " << root.string() << "\n";
        return 0;
    }
    std::string gpu_error;
    std::shared_ptr<gpu::gl::Gpu> const gpu = gpu::gl::Gpu::shared(gpu_error);
    if (!gpu) {
        char const* const required = std::getenv("SASHFOLD_REQUIRE_GPU");
        if (required && std::string(required) == "1") {
            std::cerr << "FAILED webgl conformance: no Vulkan device (" << gpu_error << ")\n";
            return 1;
        }
        std::cout << "SKIP webgl conformance: no Vulkan device (" << gpu_error << ")\n";
        return 0;
    }
    std::vector<std::string> listed;
    read_list(root, base + "00_test_list.txt", suite == "conformance2" ? std::vector<int> { 2, 0, 1 } : std::vector<int> { 1, 0, 4 }, listed);
    std::vector<std::string> pages;
    for (std::size_t i = 0; i < listed.size(); ++i) {
        if (!only.empty() && listed[i].find(only) == std::string::npos)
            continue;
        if (static_cast<int>(i % static_cast<std::size_t>(shards)) != shard % shards)
            continue;
        pages.push_back(listed[i]);
    }
    std::cout << "  " << suite << " on " << gpu->name() << ": " << pages.size() << " of " << listed.size() << " pages\n";

    std::vector<PageResult> results(pages.size());
    std::atomic<std::size_t> next { 0 };
    std::atomic<std::size_t> finished { 0 };
    std::vector<std::atomic<long>> running(static_cast<std::size_t>(jobs));
    std::vector<std::atomic<long>> since(static_cast<std::size_t>(jobs));
    auto const run_started = std::chrono::steady_clock::now();
    auto const seconds_now = [&] {
        return static_cast<long>(std::chrono::duration<double>(std::chrono::steady_clock::now() - run_started).count());
    };
    std::atomic<bool> all_done { false };
    // A page stuck outside script — in the device, in a decoder — is never
    // stopped by its deadline: the run says which one and ends.
    std::thread watchdog([&] {
        while (!all_done) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            for (std::size_t w = 0; w < running.size(); ++w) {
                long const index = running[w];
                if (index > 0 && seconds_now() - since[w] > deadline_seconds + 90) {
                    std::cerr << "HANG: " << pages[static_cast<std::size_t>(index - 1)] << " has run for more than " << deadline_seconds + 90
                              << " s outside script\n";
                    std::_Exit(3);
                }
            }
        }
    });
    std::vector<std::thread> workers;
    for (int w = 0; w < jobs; ++w) {
        workers.emplace_back([&, w] {
            for (;;) {
                std::size_t const i = next.fetch_add(1);
                if (i >= pages.size())
                    return;
                since[static_cast<std::size_t>(w)] = seconds_now();
                running[static_cast<std::size_t>(w)] = static_cast<long>(i) + 1;
                results[i] = run_page(root, pages[i], std::chrono::seconds(deadline_seconds), trace);
                running[static_cast<std::size_t>(w)] = 0;
                std::size_t const count = finished.fetch_add(1) + 1;
                if (count % 100 == 0)
                    std::cerr << "  " << count << " / " << pages.size() << "\n";
            }
        });
    }
    for (std::thread& worker : workers)
        worker.join();
    all_done = true;
    watchdog.join();

    // The score, by the suite's own folders.
    struct Score {
        long files = 0;
        long files_passed = 0;
        long assertions = 0;
        long assertions_passed = 0;
    };
    std::map<std::string, Score> scores;
    Score all;
    std::map<std::string, long> message_counts;
    std::ofstream failures_file;
    if (!failures_path.empty())
        failures_file.open(failures_path);
    for (std::size_t i = 0; i < pages.size(); ++i) {
        PageResult const& result = results[i];
        std::string const rest = pages[i].substr(base.size());
        std::string const folder = rest.substr(0, rest.find('/'));
        for (Score* score : { &scores[folder], &all }) {
            ++score->files;
            score->files_passed += result.passes() ? 1 : 0;
            score->assertions += result.passed + result.failed + (result.finished ? 0 : 1);
            score->assertions_passed += result.passed;
        }
        if (!result.finished)
            ++message_counts["(did not finish) " + normalized(result.note)];
        for (std::string const& failure : result.failures)
            ++message_counts[normalized(failure)];
        if (failures_file.is_open()) {
            if (!result.finished)
                failures_file << pages[i] << "\tUNFINISHED\t" << result.note << "\n";
            for (std::string const& failure : result.failures) {
                std::string line = failure;
                std::replace(line.begin(), line.end(), '\n', ' ');
                std::replace(line.begin(), line.end(), '\t', ' ');
                failures_file << pages[i] << "\tFAIL\t" << line << "\n";
            }
            if (result.failed > static_cast<long>(result.failures.size()))
                failures_file << pages[i] << "\tMORE\t" << result.failed - static_cast<long>(result.failures.size()) << " more failed\n";
        }
    }
    for (auto const& [folder, score] : scores) {
        std::printf("  %-22s files %4ld / %4ld  %6s   assertions %7ld / %7ld  %6s\n", folder.c_str(), score.files_passed, score.files,
            percent_of(score.files_passed, score.files).c_str(), score.assertions_passed, score.assertions,
            percent_of(score.assertions_passed, score.assertions).c_str());
    }
    std::printf("webgl %s: files %ld / %ld (%s), assertions %ld / %ld (%s), %.0f s\n", suite.c_str(), all.files_passed, all.files,
        percent_of(all.files_passed, all.files).c_str(), all.assertions_passed, all.assertions,
        percent_of(all.assertions_passed, all.assertions).c_str(), std::chrono::duration<double>(std::chrono::steady_clock::now() - run_started).count());
    if (messages > 0) {
        std::vector<std::pair<long, std::string>> common;
        for (auto const& [message, count] : message_counts)
            common.emplace_back(count, message);
        std::sort(common.rbegin(), common.rend());
        std::cout << "the failures that recur most (of the first twelve of each page):\n";
        for (std::size_t i = 0; i < common.size() && i < static_cast<std::size_t>(messages); ++i)
            std::cout << "  " << common[i].first << "  " << common[i].second << "\n";
    }

    // The baseline: what each page did the last time it was blessed.
    std::map<std::string, Baseline> baseline;
    std::vector<std::string> header;
    if (std::optional<std::string> const text = read_file(baseline_path)) {
        std::istringstream lines(*text);
        std::string line;
        while (std::getline(lines, line)) {
            if (line.empty() || line[0] == '#') {
                if (!line.empty())
                    header.push_back(line);
                continue;
            }
            std::size_t const first = line.find('\t');
            std::size_t const second = first == std::string::npos ? first : line.find('\t', first + 1);
            if (second == std::string::npos)
                continue;
            Baseline entry;
            entry.passed = std::atol(line.substr(first + 1, second - first - 1).c_str());
            entry.whole = line.substr(second + 1) == "pass";
            baseline[line.substr(0, first)] = entry;
        }
    }
    std::vector<std::string> regressions;
    long gains = 0;
    for (std::size_t i = 0; i < pages.size(); ++i) {
        PageResult const& result = results[i];
        auto const before = baseline.find(pages[i]);
        if (before == baseline.end()) {
            gains += result.passed > 0 || result.passes() ? 1 : 0;
            continue;
        }
        if ((before->second.whole && !result.passes()) || result.passed < before->second.passed) {
            regressions.push_back(pages[i] + ": " + std::to_string(result.passed) + " assertions passed" + (result.passes() ? "" : ", not the whole page")
                + " (was " + std::to_string(before->second.passed) + (before->second.whole ? ", the whole page" : "") + ")"
                + (result.failures.empty() ? (result.finished ? "" : " — " + result.note) : " — " + result.failures.front()));
        } else if (result.passed > before->second.passed || (result.passes() && !before->second.whole)) {
            ++gains;
        }
    }
    if (update) {
        if (!regressions.empty() && !accept_losses) {
            std::cerr << "REFUSED: --update would lose " << regressions.size() << " page(s) or assertions that passed before; read them, and"
                                                                                 " --accept-losses if they are to go:\n";
            for (std::string const& line : regressions)
                std::cerr << "  " << line << "\n";
            return 1;
        }
        for (std::size_t i = 0; i < pages.size(); ++i)
            baseline[pages[i]] = { results[i].passed, results[i].passes() };
        std::ofstream out(baseline_path);
        out << "# The Khronos WebGL conformance suite as this engine runs it: each page, the\n"
               "# assertions of it that pass, and whether the whole page does. A page here\n"
               "# must not come to pass fewer. Written by: webgl_conformance <checkout> <this file>\n"
               "# --suite <suite> --update (a part of the suite rewrites only its own lines).\n";
        for (auto const& [page, entry] : baseline)
            out << page << "\t" << entry.passed << "\t" << (entry.whole ? "pass" : "part") << "\n";
        std::cout << "baseline written: " << baseline.size() << " pages\n";
        return 0;
    }
    if (!regressions.empty()) {
        std::cerr << "REGRESSIONS: " << regressions.size() << "\n";
        for (std::size_t i = 0; i < regressions.size() && i < static_cast<std::size_t>(std::max(print, 1)); ++i)
            std::cerr << "  " << regressions[i] << "\n";
        return 1;
    }
    if (gains > 0)
        std::cout << "RATCHET: " << gains << " page(s) pass more than the baseline says — bless them with --update\n";
    return 0;
}
