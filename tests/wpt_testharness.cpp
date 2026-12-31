#include "a11y/Automation.h"
#include "a11y/PageSources.h"
#include "a11y/Semantics.h"
#include "a11y/Tree.h"
#include "VirtualAuthenticators.h"
#include "bindings/Driver.h"
#include "bindings/LayoutOracle.h"
#include "bindings/Realm.h"
#include "core/Unicode.h"
#include "css/Stylesheets.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "net/DataUrl.h"
#include "net/Url.h"
#include "platform/Audio.h"
#include "platform/Capture.h"
#include "platform/ScriptThread.h"
#include "text/FontManager.h"
#include "ui/Frames.h"
#include "ui/PageImages.h"
#include "WptPrograms.h"
#include "net/Cookies.h"
#include "silence.h"

#include <algorithm>
#include <atomic>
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
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#endif

// Scores the engine on the Web Platform Tests' testharness.js tests. Every
// test under the listed directories that loads /resources/testharness.js —
// a page, or a .any.js, .window.js or .worker.js script the suite's server would wrap
// in one — is loaded as if served from http://web-platform.test:8000/, its
// scripts run, and its event loop pumped on a virtual clock until the
// harness reports; each subtest's verdict is the harness's own, handed to
// the runner by the testharnessreport.js it serves in the suite's place.
// The unit scored is the subtest, as the suite's dashboards count them. The
// committed baseline lists every passing subtest: one that stops passing is
// a regression, a new pass is a ratchet to bless with --update. It is a
// folder with one file for each scored directory (editing/run is
// editing/run.txt), where each test's path is written once and its passing
// subtests follow it, one to a line after a tab: as one file, with the path
// on every line, it passed the 50 MB GitHub warns at.
//
// Everything comes from the checkout: any host under web-platform.test or
// not-web-platform.test on any port is the same tree, so a cross-origin test
// finds its other origin there; the server's programs (.py) are run, by
// tools/wpt-handlers.py; the server's substitutions ({{host}},
// {{domains[www]}}, {{ports[http][0]}}, {{location[path]}}, {{GET[name]}})
// are applied to .sub. files, and a .headers file's headers travel with the
// response. Nothing touches the network. What a program or a pipe of the
// server's holds back for a time comes when that time has passed on the
// test's own clock.

using namespace sashfold;

namespace {

constexpr int viewport_width = 800;
constexpr int viewport_height = 600;
constexpr std::string_view origin = "http://web-platform.test:8000";
constexpr std::string_view secure_origin = "https://web-platform.test:8443";
constexpr std::string_view host_name = "web-platform.test";
constexpr std::string_view alt_host_name = "not-web-platform.test";
// A sanitized build runs several times slower, and under a full parallel run
// a big file overran the deadline there that it meets alone in 1.7 s: its
// deadlines stretch — and the hang limit with them, which a test stopped
// late in native code otherwise reaches — as wptrunner's timeout multiplier
// stretches every limit for such builds.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#    define SASHFOLD_SANITIZED_BUILD 1
#elif defined(__has_feature)
#    if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#        define SASHFOLD_SANITIZED_BUILD 1
#    endif
#endif
#ifdef SASHFOLD_SANITIZED_BUILD
constexpr int deadline_multiplier = 3;
#else
constexpr int deadline_multiplier = 1;
#endif
// wptrunner's own limits: ten seconds a test, sixty for a long one. A
// tighter limit here made a big file that needs six seconds fail by turns.
constexpr auto test_deadline = std::chrono::seconds(10 * deadline_multiplier);
// A test that declares <meta name="timeout" content="long"> is given six times
// the time, as wptrunner gives it.
constexpr auto long_test_deadline = std::chrono::seconds(60 * deadline_multiplier);
constexpr int max_pumps = 20000;

// Layout runs on the process's one font manager, so the tests' layout
// questions take turns; their scripts run side by side.
std::mutex layout_mutex;
constexpr std::string_view results_marker = "__sashfold_results\n";

// The vendor's half of testdriver. The run is automated, so a driver command
// this runner does not carry out is refused at once (testdriver.js rejects
// it) instead of waiting for a person until the test times out. The keys,
// the pointer and the wheel are carried out by bindings::InputDriver, whose
// own vendor script follows this one.
constexpr std::string_view vendor_script = R"JS(
window.test_driver_internal.in_automation = true;
(function () {
    // WebDriver's virtual authenticators, carried out by the runner
    // (VirtualAuthenticators.h) through the automation channel, which the
    // accessibility half below takes away from the page afterwards.
    var automation = window.__sashfold_automation;
    if (typeof automation !== "function")
        return;
    var internal = window.test_driver_internal;
    function ask(command, parameters) {
        var answer = JSON.parse(automation("webauthn." + command, null, JSON.stringify(parameters)));
        if (answer.error)
            throw new Error(command + ": " + answer.error);
        return answer.value;
    }
    internal.add_virtual_authenticator = async function (config) { return ask("add", config); };
    internal.remove_virtual_authenticator = async function (id) { ask("remove", { authenticatorId: id }); };
    internal.add_credential = async function (id, credential) { ask("add_credential", { authenticatorId: id, credential: credential }); };
    internal.get_credentials = async function (id) { return ask("get_credentials", { authenticatorId: id }); };
    internal.remove_credential = async function (id, credentialId) { ask("remove_credential", { authenticatorId: id, credentialId: credentialId }); };
    internal.remove_all_credentials = async function (id) { ask("remove_all_credentials", { authenticatorId: id }); };
    // What the reader has said of a permission: the runner's to keep.
    internal.set_permission = async function (parameters) {
        if (automation("permission." + parameters.descriptor.name, null, parameters.state) === null)
            throw new Error("Unknown permission name");
    };
    internal.set_user_verified = async function (id, uv) { ask("set_user_verified", { authenticatorId: id, isUserVerified: uv.isUserVerified }); };
})();
)JS";

// The suite's completion callback, in the runner's hands: every result goes
// to the console as one line per subtest, the fields escaped.
constexpr std::string_view report_script = R"JS(
setup({ output: false });
add_completion_callback(function (tests, status) {
    function field(text) {
        return String(text == null ? "" : text).replace(/\\/g, "\\\\").replace(/\t/g, "\\t").replace(/\n/g, "\\n").replace(/\r/g, "\\r");
    }
    var lines = ["harness\t" + status.status + "\t" + field(status.message)];
    for (var i = 0; i < tests.length; i++)
        lines.push("test\t" + tests[i].status + "\t" + field(tests[i].name) + "\t" + field(tests[i].message));
    console.log("__sashfold_results\n" + lines.join("\n"));
});
)JS";

std::optional<std::string> read_file(std::filesystem::path const& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return std::nullopt;
    std::ostringstream stream;
    stream << file.rdbuf();
    return std::move(stream).str();
}

std::vector<std::string> read_lines(std::filesystem::path const& path)
{
    std::vector<std::string> lines;
    std::optional<std::string> const text = read_file(path);
    if (!text)
        return lines;
    std::string current;
    for (char const c : *text) {
        if (c == '\n') {
            if (!current.empty() && current.back() == '\r')
                current.pop_back();
            if (!current.empty() && current[0] != '#')
                lines.push_back(current);
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.empty() && current[0] != '#')
        lines.push_back(current);
    return lines;
}

constexpr std::string_view baseline_header = "# The testharness subtests under ";

// Every subtest a baseline folder lists, as "id\tescaped subtest name": a
// line that does not start with a tab names a test, and each line after it
// that does is one of its subtests. A folder that is not there lists none.
std::set<std::string> read_baseline(std::filesystem::path const& folder)
{
    std::set<std::string> baseline;
    std::error_code error;
    for (auto const& entry : std::filesystem::recursive_directory_iterator(folder, error)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".txt")
            continue;
        std::string id;
        for (std::string const& line : read_lines(entry.path())) {
            if (line[0] != '\t')
                id = line;
            else if (!id.empty())
                baseline.insert(id + line);
        }
    }
    return baseline;
}

// Writes `passing` into a baseline folder, one file for each directory a
// passing subtest's test was found under, and removes the folder's other
// lists (a directory no longer scored, or with nothing passing).
bool write_baseline(std::filesystem::path const& folder, std::vector<std::string> const& directories,
    std::map<std::string, std::size_t> const& directory_of, std::set<std::string> const& passing)
{
    std::vector<std::vector<std::string_view>> lines(directories.size());
    for (std::string const& line : passing) {
        std::string_view const view = line;
        auto const found = directory_of.find(std::string(view.substr(0, view.find('\t'))));
        if (found == directory_of.end()) {
            std::cerr << "a passing subtest of no scored directory: " << line << "\n";
            return false;
        }
        lines[found->second].push_back(view);
    }
    std::set<std::filesystem::path> written;
    for (std::size_t d = 0; d < directories.size(); ++d) {
        if (lines[d].empty())
            continue;
        std::filesystem::path const file = folder / (directories[d] + ".txt");
        std::error_code error;
        std::filesystem::create_directories(file.parent_path(), error);
        std::ofstream out(file, std::ios::binary);
        out << baseline_header << directories[d]
            << " that pass: each test's path, then its passing subtests,\n"
               "# one to a line after a tab (tabs and newlines in a name escaped). A listed subtest that fails is a\n"
               "# regression. Re-bless with: wpt_testharness <checkout> <directories> <this file's folder> --update\n";
        std::string_view test;
        for (std::string_view const line : lines[d]) {
            std::size_t const tab = line.find('\t');
            if (line.substr(0, tab) != test) {
                test = line.substr(0, tab);
                out << test << '\n';
            }
            out << line.substr(tab) << '\n';
        }
        if (!out) {
            std::cerr << "could not write " << file.string() << "\n";
            return false;
        }
        written.insert(file.lexically_normal());
    }
    // Only a list this runner wrote is removed: a folder named by mistake
    // keeps its other files.
    std::error_code error;
    std::vector<std::filesystem::path> stale;
    for (auto const& entry : std::filesystem::recursive_directory_iterator(folder, error)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".txt"
            || written.contains(entry.path().lexically_normal()))
            continue;
        std::optional<std::string> const text = read_file(entry.path());
        if (text && text->starts_with(baseline_header))
            stale.push_back(entry.path());
    }
    for (std::filesystem::path const& file : stale)
        std::filesystem::remove(file, error);
    return true;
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

// The report's field escaping, undone; and done again for the baseline.
std::string unescape_field(std::string_view text)
{
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\\' || i + 1 >= text.size()) {
            out += text[i];
            continue;
        }
        char const next = text[++i];
        out += next == 't' ? '\t' : next == 'n' ? '\n' : next == 'r' ? '\r' : next;
    }
    return out;
}

std::string escape_field(std::string_view text)
{
    std::string out;
    for (char const c : text) {
        if (c == '\\')
            out += "\\\\";
        else if (c == '\t')
            out += "\\t";
        else if (c == '\n')
            out += "\\n";
        else if (c == '\r')
            out += "\\r";
        else
            out += c;
    }
    return out;
}

std::string json_escaped(std::string_view text)
{
    std::string out;
    for (char const c : text) {
        if (c == '"' || c == '\\')
            out += '\\';
        if (c == '\n')
            out += "\\n";
        else if (c == '\t')
            out += "\\t";
        else if (static_cast<unsigned char>(c) < 0x20)
            out += ' ';
        else
            out += c;
    }
    return out;
}

std::string html_escaped(std::string_view text)
{
    std::string out;
    for (char const c : text) {
        if (c == '&')
            out += "&amp;";
        else if (c == '<')
            out += "&lt;";
        else if (c == '>')
            out += "&gt;";
        else if (c == '"')
            out += "&quot;";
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

// --- The server's substitutions -----------------------------------------------------------

// The suite's server configuration, as far as tests read it through {{…}}:
// its host, the subdomains it answers on, the second host of another site,
// and its ports by scheme.
std::string domain_for(std::string_view subdomain, std::string_view base)
{
    if (subdomain.empty())
        return std::string(base);
    // The two non-ASCII subdomains the suite's server configures, as the
    // URL parser would write them.
    if (subdomain == "élève")
        return "xn--lve-6lad." + std::string(base);
    if (subdomain == "天気の良い日")
        return "xn--n8j6ds53lwwkrqhv28a." + std::string(base);
    return std::string(subdomain) + "." + std::string(base);
}

std::string port_for(std::string_view scheme, std::size_t index)
{
    static std::map<std::string, std::vector<int>, std::less<>> const ports = {
        { "http", { 8000, 8001 } }, { "http-private", { 8002 } }, { "http-public", { 8003 } },
        { "https", { 8443, 8444 } }, { "https-private", { 8445 } }, { "https-public", { 8446 } },
        { "ws", { 8880, 8881 } }, { "wss", { 8888, 8889 } }, { "h2", { 9000 } }, { "webtransport-h3", { 11000 } },
    };
    auto const it = ports.find(scheme);
    if (it == ports.end() || index >= it->second.size())
        return "";
    return std::to_string(it->second[index]);
}

// One {{…}} expression, for the request at `url`; nullopt leaves it as it is.
std::optional<std::string> substitution(std::string_view expression, net::Url const& url,
    std::map<std::string, std::string>& variables, int& uuids, std::vector<net::Header> const* sent)
{
    std::string const text = trimmed(expression);
    if (text.starts_with("$")) {
        std::size_t const colon = text.find(':');
        if (colon == std::string::npos) {
            auto const it = variables.find(text.substr(1));
            return it == variables.end() ? std::optional<std::string>(std::nullopt) : std::optional<std::string>(it->second);
        }
        std::optional<std::string> const value = substitution(text.substr(colon + 1), url, variables, uuids, sent);
        if (value)
            variables[text.substr(1, colon - 1)] = *value;
        return value;
    }
    // name, name[index], name[index][index]
    std::string name = text;
    std::vector<std::string> indexes;
    if (std::size_t const bracket = text.find('['); bracket != std::string::npos) {
        name = text.substr(0, bracket);
        std::size_t at = bracket;
        while (at < text.size() && text[at] == '[') {
            std::size_t const close = text.find(']', at);
            if (close == std::string::npos)
                return std::nullopt;
            indexes.push_back(text.substr(at + 1, close - at - 1));
            at = close + 1;
        }
    }
    auto const index_at = [&](std::size_t i) { return i < indexes.size() ? indexes[i] : std::string(); };
    if (name == "host")
        return std::string(host_name);
    if (name == "domains")
        return domain_for(index_at(0), host_name);
    if (name == "hosts") {
        std::string const base = index_at(0) == "alt" ? std::string(alt_host_name) : std::string(host_name);
        return domain_for(index_at(1), base);
    }
    if (name == "ports") {
        std::size_t const index = indexes.size() > 1 ? static_cast<std::size_t>(std::atoi(indexes[1].c_str())) : 0;
        return port_for(index_at(0), index);
    }
    if (name == "location") {
        std::string const field = index_at(0);
        if (field == "scheme")
            return url.scheme;
        if (field == "host")
            return url.host_with_port();
        if (field == "hostname")
            return url.serialize_host();
        if (field == "port")
            return url.port_string();
        if (field == "path")
            return url.serialize_path();
        if (field == "query")
            return url.query ? *url.query : std::string();
        if (field == "server")
            return url.scheme + "://" + url.host_with_port();
        return std::nullopt;
    }
    if (name == "GET") {
        std::string const wanted = index_at(0);
        for (std::string const& pair : split(url.query ? *url.query : std::string(), '&')) {
            std::size_t const equals = pair.find('=');
            if (pair.substr(0, equals) == wanted)
                return equals == std::string::npos ? std::string() : percent_decode(pair.substr(equals + 1));
        }
        return std::string();
    }
    if (name == "url_base")
        return std::string("/");
    if (name.starts_with("uuid(")) {
        std::string const number = std::to_string(++uuids);
        return "00000000-0000-4000-8000-" + std::string(12 - std::min<std::size_t>(12, number.size()), '0') + number;
    }
    if (name.starts_with("header_or_default(")) {
        std::size_t const comma = name.find(',');
        std::size_t const close = name.rfind(')');
        if (comma == std::string::npos || close == std::string::npos || close < comma)
            return std::nullopt;
        std::string const* const header = sent ? net::find_header(*sent, trimmed(name.substr(18, comma - 18))) : nullptr;
        return header ? *header : trimmed(name.substr(comma + 1, close - comma - 1));
    }
    if (name == "headers" && sent) {
        std::string const* const header = net::find_header(*sent, index_at(0));
        return header ? *header : std::string();
    }
    if (name.starts_with("header("))
        return std::string();
    return std::nullopt;
}

// The `sub` pipe the server applies to every .sub. file, and to any other a
// request names it for: `sent` are that request's headers.
std::string substitute(std::string const& text, net::Url const& url, std::vector<net::Header> const* sent = nullptr, bool escaped = true)
{
    std::map<std::string, std::string> variables;
    int uuids = 0;
    std::string out;
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t const open = text.find("{{", at);
        if (open == std::string::npos) {
            out.append(text, at, std::string::npos);
            break;
        }
        std::size_t const close = text.find("}}", open + 2);
        if (close == std::string::npos) {
            out.append(text, at, std::string::npos);
            break;
        }
        out.append(text, at, open - at);
        std::optional<std::string> const value = substitution(text.substr(open + 2, close - open - 2), url, variables, uuids, sent);
        if (!value) {
            out.append(text, open, close + 2 - open);
        } else if (!escaped) {
            out += *value;
        } else {
            for (char const c : *value) {
                switch (c) {
                case '&': out += "&amp;"; break;
                case '<': out += "&lt;"; break;
                case '>': out += "&gt;"; break;
                case '"': out += "&quot;"; break;
                case '\'': out += "&#x27;"; break;
                default: out += c;
                }
            }
        }
        at = close + 2;
    }
    return out;
}

// wptserve's `pipe` query parameter, the parts this runner honors:
// header(Name,Value), status(Code) and sub, separated by `|`.
void apply_pipes(net::FetchResponse& response, net::Url const& url, std::vector<net::Header> const& sent)
{
    if (!url.query)
        return;
    auto decode = [](std::string_view text) {
        std::string out;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '%' && i + 2 < text.size() && std::isxdigit(static_cast<unsigned char>(text[i + 1])) && std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
                out += static_cast<char>(std::stoi(std::string(text.substr(i + 1, 2)), nullptr, 16));
                i += 2;
            } else {
                out += text[i] == '+' ? ' ' : text[i];
            }
        }
        return out;
    };
    for (std::string const& pair : split(*url.query, '&')) {
        if (!pair.starts_with("pipe="))
            continue;
        std::string const pipes = decode(std::string_view(pair).substr(5));
        for (std::string const& pipe : split(pipes, '|')) {
            if (pipe == "sub" || pipe == "sub(none)" || pipe == "sub(html)") {
                std::string const body = substitute(std::string(response.body.begin(), response.body.end()), url, &sent, pipe != "sub(none)");
                response.body.assign(body.begin(), body.end());
                continue;
            }
            std::size_t const open = pipe.find('(');
            std::size_t const close = pipe.rfind(')');
            if (open == std::string::npos || close == std::string::npos || close < open)
                continue;
            std::string const name = pipe.substr(0, open);
            std::string const inside = pipe.substr(open + 1, close - open - 1);
            if (name == "status") {
                response.status = std::atoi(inside.c_str());
                response.status_text = response.status >= 200 && response.status <= 299 ? "OK" : "Error";
            } else if (name == "header") {
                std::size_t const comma = inside.find(',');
                if (comma == std::string::npos)
                    continue;
                std::string const header = inside.substr(0, comma);
                std::string value = inside.substr(comma + 1);
                if (std::size_t const second = value.find(','); second != std::string::npos && value.substr(second + 1) == "True")
                    value = value.substr(0, second);
                std::erase_if(response.headers, [&](net::Header const& h) { return lowercased(h.name) == lowercased(header); });
                response.headers.push_back(net::Header { header, value });
            }
        }
    }
}

// --- Serving the checkout ------------------------------------------------------------------

struct Served {
    std::string body;
    std::string content_type;
    std::vector<net::Header> headers;
};

std::string content_type_for(std::string const& rel)
{
    std::string const path = lowercased(rel);
    auto const ends = [&](std::string_view suffix) { return path.ends_with(suffix); };
    if (ends(".html") || ends(".htm"))
        return "text/html";
    if (ends(".xhtml") || ends(".xht"))
        return "application/xhtml+xml";
    if (ends(".js") || ends(".mjs"))
        return "text/javascript";
    if (ends(".css"))
        return "text/css";
    if (ends(".json"))
        return "application/json";
    if (ends(".txt"))
        return "text/plain";
    if (ends(".svg"))
        return "image/svg+xml";
    if (ends(".png"))
        return "image/png";
    if (ends(".gif"))
        return "image/gif";
    if (ends(".jpg") || ends(".jpeg"))
        return "image/jpeg";
    if (ends(".xml"))
        return "application/xml";
    if (ends(".wasm"))
        return "application/wasm";
    if (ends(".webm"))
        return "video/webm";
    if (ends(".mp4") || ends(".m4v"))
        return "video/mp4";
    if (ends(".ogv"))
        return "video/ogg";
    if (ends(".oga") || ends(".ogg"))
        return "audio/ogg";
    if (ends(".mp3"))
        return "audio/mpeg";
    if (ends(".wav"))
        return "audio/wav";
    if (ends(".pdf"))
        return "application/pdf";
    return "application/octet-stream";
}

// What encoding/resources's three programs answer: bytes said to be in the
// encoding `label` names.
std::optional<Served> encoding_answer(net::Url const& target)
{
    std::string const path = target.serialize_path();
    std::string const query = target.query.value_or("");
    if (!path.starts_with("/encoding/resources/") || !query.starts_with("label="))
        return std::nullopt;
    std::string const label = percent_decode(query.substr(6));
    if (path.ends_with("/single-byte-raw.py")) {
        std::string bytes;
        for (int byte = 0; byte < 255; ++byte)
            bytes += static_cast<char>(static_cast<unsigned char>(byte));
        return Served { std::move(bytes), "text/plain;charset=" + label, {} };
    }
    if (path.ends_with("/text-plain-charset.py"))
        return Served { "hello encoding", "text/plain;charset=" + label, {} };
    if (path.ends_with("/text-html-meta-charset.py"))
        return Served { "<meta charset=\"" + label + "\">hello encoding", "text/html", {} };
    return std::nullopt;
}

// The `// META:` lines at the top of a .any.js or .window.js script.
std::vector<std::pair<std::string, std::string>> script_metadata(std::string const& source)
{
    std::vector<std::pair<std::string, std::string>> out;
    std::size_t at = 0;
    while (at < source.size()) {
        std::size_t const end = source.find('\n', at);
        std::string const line = trimmed(source.substr(at, end == std::string::npos ? std::string::npos : end - at));
        if (!line.starts_with("//"))
            break;
        if (line.starts_with("// META:")) {
            std::string const rest = trimmed(line.substr(8));
            std::size_t const equals = rest.find('=');
            if (equals != std::string::npos)
                out.emplace_back(trimmed(rest.substr(0, equals)), trimmed(rest.substr(equals + 1)));
        }
        if (end == std::string::npos)
            break;
        at = end + 1;
    }
    return out;
}

// Whether a .any.js script has a window variant: it does unless a global
// line names other globals only.
bool wants_window(std::string const& source)
{
    for (auto const& [key, value] : script_metadata(source)) {
        if (key != "global")
            continue;
        for (std::string const& global : split(value, ',')) {
            std::string const name = trimmed(global);
            if (name == "window")
                return true;
        }
        return false;
    }
    return true;
}

class Server {
public:
    explicit Server(std::filesystem::path root)
        : m_root(std::move(root))
    {
    }

    // The checkout-relative path a URL names, when it names one inside it:
    // every host of the suite's two sites is the same tree.
    std::optional<std::string> rel_path_for(net::Url const& url) const
    {
        if (url.scheme != "http" && url.scheme != "https")
            return std::nullopt;
        if (url.host != host_name && !url.host.ends_with(std::string(".") + std::string(host_name))
            && url.host != alt_host_name && !url.host.ends_with(std::string(".") + std::string(alt_host_name)))
            return std::nullopt;
        std::string path = percent_decode(url.serialize_path());
        if (path.empty() || path[0] != '/' || path.find("..") != std::string::npos)
            return std::nullopt;
        return path.substr(1);
    }

    // A test whose name says ".https." is served over HTTPS, as the suite's
    // server and wptrunner load it: what it tests is a secure context's.
    static std::optional<net::Url> url_for(std::string const& rel)
    {
        if (rel.find(".https.") != std::string::npos)
            return net::parse_url(std::string(secure_origin) + "/" + rel);
        return net::parse_url(std::string(origin) + "/" + rel);
    }

    std::optional<Served> serve(net::Url const& url, std::vector<net::Header> const* sent = nullptr) const
    {
        std::optional<std::string> rel = rel_path_for(url);
        if (!rel)
            return std::nullopt;
        if (*rel == "resources/testharnessreport.js")
            return Served { std::string(report_script), "text/javascript", {} };
        // The vendor's half of testdriver: the runner's own commands
        // (vendor_script), then the accessibility commands, which the
        // engine's model answers (a11y/Automation.h) through a function the
        // realm puts on the window for that script to take.
        if (*rel == "resources/testdriver-vendor.js")
            return Served { std::string(vendor_script) + "\n" + std::string(bindings::InputDriver::vendor_script()) + "\n"
                    + std::string(a11y::testdriver_vendor_script()),
                "text/javascript", {} };
        // The IDL parser every idlharness test loads is served by the
        // suite's server under a name of its own: the file is elsewhere.
        if (*rel == "resources/WebIDLParser.js")
            rel = "resources/webidl2/lib/webidl2.js";
        if (rel->ends_with(".any.html"))
            return wrapper(*rel, rel->substr(0, rel->size() - 9) + ".any.js", true, url);
        if (rel->ends_with(".window.html"))
            return wrapper(*rel, rel->substr(0, rel->size() - 12) + ".window.js", false, url);
        if (rel->ends_with(".worker.html") && !rel->ends_with(".any.worker.html"))
            return worker_wrapper(rel->substr(0, rel->size() - 12) + ".worker.js", url);
        // A directory is answered with a listing of its entries, as the
        // suite's server answers one, rather than with an empty body: a
        // frame pointed at another site's root has a document of that origin.
        std::error_code error;
        if (std::filesystem::is_directory(m_root / *rel, error))
            return Served { directory_listing(*rel), "text/html", {} };
        std::optional<std::string> body = read_file(m_root / *rel);
        if (!body)
            return std::nullopt;
        if (rel->find(".sub.") != std::string::npos)
            body = substitute(*body, url, sent);
        // One that is a whole response as it stands, its head in its text.
        if (rel->ends_with(".asis")) {
            Served whole { {}, "application/octet-stream", {} };
            std::size_t at = body->find('\n');
            while (at != std::string::npos) {
                std::size_t const end = body->find('\n', at + 1);
                std::string const line = trimmed(body->substr(at + 1, end == std::string::npos ? std::string::npos : end - at - 1));
                at = end;
                if (line.empty())
                    break;
                if (std::size_t const colon = line.find(':'); colon != std::string::npos)
                    whole.headers.push_back({ line.substr(0, colon), trimmed(line.substr(colon + 1)) });
            }
            if (at != std::string::npos)
                whole.body = body->substr(at + 1);
            return whole;
        }
        Served served { std::move(*body), content_type_for(*rel), headers_for(*rel, url) };
        if (std::string const* type = net::find_header(served.headers, "Content-Type"))
            served.content_type = *type;
        return served;
    }

    std::filesystem::path const& root() const { return m_root; }

private:
    // The page the suite's server makes for a directory: a link to each
    // entry, the subdirectories marked with a slash.
    std::string directory_listing(std::string const& rel) const
    {
        auto const escaped = [](std::string const& text) {
            std::string out;
            for (char const c : text) {
                if (c == '&')
                    out += "&amp;";
                else if (c == '<')
                    out += "&lt;";
                else if (c == '>')
                    out += "&gt;";
                else if (c == '"')
                    out += "&quot;";
                else
                    out += c;
            }
            return out;
        };
        std::vector<std::string> names;
        std::error_code error;
        for (auto const& entry : std::filesystem::directory_iterator(m_root / rel, error))
            names.push_back(entry.path().filename().string() + (entry.is_directory(error) ? "/" : ""));
        std::sort(names.begin(), names.end());
        std::string const path = "/" + rel + (rel.empty() || rel.ends_with('/') ? "" : "/");
        std::string page = "<!DOCTYPE html>\n<title>Directory listing for " + escaped(path) + "</title>\n<h1>Directory listing for "
            + escaped(path) + "</h1>\n<ul>\n";
        if (!rel.empty())
            page += "<li class=\"dir\"><a href=\"..\">..</a></li>\n";
        for (std::string const& name : names)
            page += "<li class=\"" + std::string(name.ends_with('/') ? "dir" : "file") + "\"><a href=\"" + escaped(name) + "\">" + escaped(name) + "</a></li>\n";
        return page + "</ul>\n";
    }

    // A .headers file beside a resource: one header per line.
    std::vector<net::Header> headers_for(std::string const& rel, net::Url const& url) const
    {
        std::vector<net::Header> headers;
        std::optional<std::string> text = read_file(m_root / (rel + ".headers"));
        if (!text)
            return headers;
        if (rel.find(".sub.") != std::string::npos)
            text = substitute(*text, url);
        for (std::string const& line : split(*text, '\n')) {
            std::size_t const colon = line.find(':');
            if (colon == std::string::npos)
                continue;
            headers.push_back(net::Header { trimmed(line.substr(0, colon)), trimmed(line.substr(colon + 1)) });
        }
        return headers;
    }

    // The page the server generates for a .worker.js script, which loads the
    // harness itself: a page that starts it and takes its results as its own.
    std::optional<Served> worker_wrapper(std::string const& script_rel, net::Url const& url) const
    {
        std::optional<std::string> const source = read_file(m_root / script_rel);
        if (!source)
            return std::nullopt;
        std::string meta;
        for (auto const& [key, value] : script_metadata(*source)) {
            if (key == "timeout" && value == "long")
                meta += "<meta name=\"timeout\" content=\"long\">\n";
        }
        std::string const query = url.query ? "?" + *url.query : std::string();
        return Served { "<!doctype html>\n<meta charset=utf-8>\n" + meta
                + "<script src=\"/resources/testharness.js\"></script>\n<script src=\"/resources/testharnessreport.js\"></script>\n"
                  "<div id=log></div>\n<script>\nfetch_tests_from_worker(new Worker(\"/"
                + script_rel + query + "\"));\n</script>\n",
            "text/html", {} };
    }

    // The page the server generates around a .any.js or .window.js script.
    std::optional<Served> wrapper(std::string const& rel, std::string const& script_rel, bool any, net::Url const& url) const
    {
        std::optional<std::string> const source = read_file(m_root / script_rel);
        if (!source)
            return std::nullopt;
        std::string meta;
        std::string scripts;
        for (auto const& [key, value] : script_metadata(*source)) {
            if (key == "timeout" && value == "long")
                meta += "<meta name=\"timeout\" content=\"long\">\n";
            else if (key == "title")
                meta += "<title>" + html_escaped(value) + "</title>\n";
            else if (key == "script")
                scripts += "<script src=\"" + html_escaped(value) + "\"></script>\n";
        }
        std::string body = "<!doctype html>\n<meta charset=utf-8>\n" + meta;
        if (any)
            body += "<script>\nself.GLOBAL = {\n  isWindow: function() { return true; },\n  isWorker: function() { return false; },\n"
                    "  isShadowRealm: function() { return false; },\n};\n</script>\n";
        body += "<script src=\"/resources/testharness.js\"></script>\n<script src=\"/resources/testharnessreport.js\"></script>\n"
            + scripts + "<div id=log></div>\n<script src=\"/" + html_escaped(script_rel) + url.search() + "\"></script>\n";
        // wptserve gives the generated page the script's own .headers.
        std::vector<net::Header> headers = headers_for(script_rel, url);
        for (net::Header& h : headers_for(rel, url))
            headers.push_back(std::move(h));
        return Served { std::move(body), "text/html", std::move(headers) };
    }

    std::filesystem::path m_root;
};

// --- The network a test sees ---------------------------------------------------------------

// The time a trickle pipe holds a response back for, in seconds: every "d"
// among its steps, before the headers when it begins with one.
double trickled(net::Url const& url)
{
    double seconds = 0;
    for (std::string const& pair : split(url.query.value_or(""), '&')) {
        if (!pair.starts_with("pipe="))
            continue;
        std::string const pipes = percent_decode(std::string_view(pair).substr(5));
        std::size_t const open = pipes.find("trickle(");
        if (open == std::string::npos)
            continue;
        std::size_t const from = open + 8;
        for (std::string const& step : split(pipes.substr(from, pipes.find(')', from) - from), ':')) {
            if (step.starts_with("d"))
                seconds += std::atof(step.c_str() + 1);
        }
    }
    return seconds;
}

// One test's requests: each answered at once, with the time it takes to
// come, by the checkout's files and programs, through every redirect, with
// the test's own cookies.
class Network {
public:
    struct Answer {
        net::FetchResult result;
        double delay = 0; // in milliseconds
        bool endless = false;
    };

    Network(Server const& server, std::string partition)
        : m_server(server)
        , m_partition(std::move(partition))
    {
    }

    net::CookieJar& cookies() { return m_cookies; }

    Answer fetch(net::Url const& target, net::ResourceRequest const& request, net::RequestGuard const& guard)
    {
        Answer answer;
        net::Url current = target;
        std::string method = request.method;
        std::vector<std::uint8_t> body = request.body;
        std::vector<net::Header> headers = request.headers;
        bool redirected = false;
        bool origin_withheld = false;
        bool left_origin = false;
        for (int hop = 0; hop <= 20; ++hop) {
            if (redirected && guard.refusal) {
                if (std::optional<std::string> refused = guard.refusal(current, true)) {
                    answer.result = { std::nullopt, *refused };
                    return answer;
                }
            }
            std::optional<net::FetchResponse> response = one(current, method, headers, body, request.credentials, guard, answer);
            if (!response)
                return answer;
            if (guard.response_refusal) {
                if (std::optional<std::string> refused = guard.response_refusal(current, response->headers)) {
                    answer.result = { std::nullopt, *refused };
                    return answer;
                }
            }
            std::string const* const location
                = response->status >= 300 && response->status < 400 && request.follow_redirects ? net::find_header(response->headers, "location") : nullptr;
            if (!location) {
                response->final_url = current;
                response->redirected = redirected;
                response->origin_withheld = origin_withheld;
                response->left_origin = left_origin;
                if (method == "HEAD")
                    response->body.clear();
                answer.result = { std::move(response), "" };
                return answer;
            }
            std::optional<net::Url> next = net::parse_url(*location, &current);
            if (!next || (next->scheme != "http" && next->scheme != "https")) {
                answer.result = { std::nullopt, "a redirect to nowhere: " + *location };
                return answer;
            }
            // (A redirect without a fragment keeps the one there was.)
            if (!next->fragment)
                next->fragment = current.fragment;
            origin_withheld = net::withhold_origin(headers, current, *next) || origin_withheld;
            if (response->status == 303 || ((response->status == 301 || response->status == 302) && method == "POST")) {
                if (method != "GET" && method != "HEAD") {
                    method = "GET";
                    body.clear();
                    std::erase_if(headers, [](net::Header const& header) { return lowercased(header.name).starts_with("content-"); });
                }
            }
            left_origin = left_origin || next->serialize_origin() != target.serialize_origin();
            current = std::move(*next);
            redirected = true;
        }
        answer.result = { std::nullopt, "too many redirects" };
        return answer;
    }

private:
    static std::int64_t now()
    {
        return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    std::optional<net::FetchResponse> one(net::Url const& target, std::string const& method, std::vector<net::Header> const& headers,
        std::vector<std::uint8_t> const& body, bool credentials, net::RequestGuard const& guard, Answer& answer)
    {
        net::FetchResponse response;
        response.status = 200;
        response.status_text = "OK";
        // A data: URL is its own response, as a browser's loader makes it.
        if (target.scheme == "data") {
            std::optional<net::DataUrlPayload> payload = net::parse_data_url(target);
            if (!payload) {
                answer.result.error = "a data: URL that does not parse";
                return std::nullopt;
            }
            response.headers.push_back({ "Content-Type", payload->mime_type });
            response.body = std::move(payload->bytes);
            return response;
        }
        std::optional<std::string> const rel = m_server.rel_path_for(target);
        if (!rel) {
            answer.result.error = "no such host";
            return std::nullopt;
        }
        if (rel->ends_with(".py")) {
            if (std::optional<Served> made = encoding_answer(target)) {
                response.headers.push_back({ "Content-Type", made->content_type });
                response.body.assign(made->body.begin(), made->body.end());
                return response;
            }
            std::vector<net::Header> sent = headers;
            if (credentials) {
                if (std::string const held = m_cookies.cookie_header(target, nullptr, now()); !held.empty())
                    sent.push_back({ "Cookie", held });
            }
            if (!net::find_header(sent, "Accept"))
                sent.push_back({ "Accept", "*/*" });
            sent.push_back({ "User-Agent", "Mozilla/5.0 (X11; Linux x86_64) Sashfold/0.0 wpt" });
            if (guard.referrer) {
                if (!guard.referrer->empty())
                    sent.push_back({ "Referer", *guard.referrer });
            } else if (guard.client && !guard.client_opaque && !net::find_header(sent, "Referer")
                && (guard.client->scheme == "http" || guard.client->scheme == "https")) {
                // (The policy a page has when it says nothing:
                // strict-origin-when-cross-origin.)
                net::Url from = *guard.client;
                from.fragment.reset();
                bool const same = from.serialize_origin() == target.serialize_origin();
                if (same || !(from.scheme == "https" && target.scheme == "http"))
                    sent.push_back({ "Referer", same ? from.serialize(true) : from.serialize_origin() + "/" });
            }
            std::optional<test::ProgramAnswer> made
                = test::WptPrograms::of_this_thread(m_server.root()).ask(method, target.serialize(true), sent, body, m_partition);
            if (!made || made->status == 0) {
                answer.endless = made && made->endless;
                answer.result.error = "the server's program gave no answer";
                return std::nullopt;
            }
            answer.delay += made->body_delay * 1000;
            answer.endless = made->endless;
            response.status = made->status;
            response.status_text = std::move(made->reason);
            response.headers = std::move(made->headers);
            response.body = std::move(made->body);
            if (credentials)
                m_cookies.store(target, nullptr, response.headers, now());
            return response;
        }
        // The suite's server gives its files to a GET, a HEAD and a POST.
        std::vector<net::Header> sent = headers;
        if (guard.referrer && !guard.referrer->empty())
            sent.push_back({ "Referer", *guard.referrer });
        std::optional<Served> served = method == "GET" || method == "HEAD" || method == "POST" ? m_server.serve(target, &sent) : std::nullopt;
        if (!served) {
            // A file it does not have is its 404 answer.
            response.status = 404;
            response.status_text = "Not Found";
            served = Served { R"({"error": {"code": 404, "message": null}})", "application/json", {} };
        }
        response.headers = std::move(served->headers);
        if (!net::find_header(response.headers, "Content-Type"))
            response.headers.push_back(net::Header { "Content-Type", served->content_type });
        response.body.assign(served->body.begin(), served->body.end());
        apply_pipes(response, target, sent);
        answer.delay += trickled(target) * 1000;
        if (credentials)
            m_cookies.store(target, nullptr, response.headers, now());
        return response;
    }

    Server const& m_server;
    std::string m_partition;
    net::CookieJar m_cookies;
};

// --- Which files are tests -----------------------------------------------------------------

bool excluded_path(std::vector<std::string> const& parts)
{
    if (parts.size() < 2 || parts[0] == "common" || parts[0] == "resources")
        return true;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        if (parts[i] == "resources" || parts[i] == "support" || parts[i] == "tools" || parts[i] == "crashtests")
            return true;
    }
    return false;
}

// The value of an attribute in the text of one tag, quoted or bare, or
// nothing when the tag does not carry it.
std::optional<std::string> tag_attribute(std::string_view tag, std::string_view name)
{
    auto const spacing = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
    for (std::size_t at = 0; (at = tag.find(name, at)) != std::string_view::npos; at += name.size()) {
        if (at == 0 || !spacing(tag[at - 1]))
            continue;
        std::size_t i = at + name.size();
        while (i < tag.size() && spacing(tag[i]))
            ++i;
        if (i >= tag.size() || tag[i] != '=')
            continue;
        ++i;
        while (i < tag.size() && spacing(tag[i]))
            ++i;
        if (i >= tag.size())
            return std::nullopt;
        if (tag[i] == '"' || tag[i] == '\'') {
            char const quote = tag[i++];
            std::size_t const end = tag.find(quote, i);
            if (end == std::string_view::npos)
                return std::nullopt;
            return std::string(tag.substr(i, end - i));
        }
        std::size_t end = i;
        while (end < tag.size() && !spacing(tag[end]) && tag[end] != '>')
            ++end;
        return std::string(tag.substr(i, end - i));
    }
    return std::nullopt;
}

// The variants a test declares, each a query (or fragment) to be appended to
// its URL: `<meta name="variant" content="?file=adoption01">`. The suite runs
// the file once per variant and counts each run as its own test, because the
// file reads its own query to decide what to do — html5lib_url.html, for one,
// asserts "bad config" when it cannot find a file name there. A file with no
// such meta runs once, at its plain URL.
std::vector<std::string> variants_of(std::string_view source)
{
    std::vector<std::string> out;
    for (std::size_t at = 0; (at = source.find("<meta", at)) != std::string_view::npos;) {
        std::size_t const end = source.find('>', at);
        if (end == std::string_view::npos)
            break;
        std::string_view const tag = source.substr(at, end - at);
        at = end + 1;
        std::optional<std::string> const name = tag_attribute(tag, "name");
        if (!name || lowercased(*name) != "variant")
            continue;
        std::optional<std::string> content = tag_attribute(tag, "content");
        out.push_back(content ? std::move(*content) : std::string());
    }
    return out;
}

// The test's ids — the paths the suite's manifest names it by — for a file
// under the checkout: one per declared variant, or the one path for a file
// that declares none, and nothing at all for a file that is not a
// testharness test.
std::vector<std::string> test_ids_for(std::filesystem::path const& root, std::string const& rel)
{
    std::vector<std::string> const parts = split(rel, '/');
    if (excluded_path(parts))
        return {};
    std::string const& filename = parts.back();
    if (filename.starts_with(".") || filename.starts_with("MANIFEST"))
        return {};
    std::string const lower = lowercased(filename);
    if (lower.ends_with(".any.js")) {
        std::optional<std::string> const source = read_file(root / rel);
        if (!source || !wants_window(*source))
            return {};
        return { rel.substr(0, rel.size() - 7) + ".any.html" };
    }
    if (lower.ends_with(".window.js"))
        return { rel.substr(0, rel.size() - 10) + ".window.html" };
    if (lower.ends_with(".worker.js"))
        return { rel.substr(0, rel.size() - 10) + ".worker.html" };
    if (!(lower.ends_with(".html") || lower.ends_with(".htm") || lower.ends_with(".xhtml") || lower.ends_with(".xht")
            || lower.ends_with(".svg")))
        return {};
    std::string const stem = std::filesystem::path(filename).stem().string();
    if (stem.ends_with("-manual") || stem.ends_with("-ref"))
        return {};
    std::optional<std::string> const source = read_file(root / rel);
    if (!source || source->find("testharness.js") == std::string::npos)
        return {};
    std::vector<std::string> const variants = variants_of(*source);
    if (variants.empty())
        return { rel };
    std::vector<std::string> ids;
    ids.reserve(variants.size());
    for (std::string const& variant : variants)
        ids.push_back(rel + variant);
    return ids;
}

// --- Running one test ---------------------------------------------------------------------

struct SubtestResult {
    std::string name;
    int status = 3; // the harness's: 0 pass, 1 fail, 2 timeout, 3 not run, 4 precondition failed
    std::string message;
};

struct TestResult {
    bool completed = false; // the harness reported
    int harness_status = 0; // 0 ok, 1 error, 2 timeout, 3 precondition failed
    std::string harness_message; // or why it never reported
    std::vector<SubtestResult> subtests;
    double seconds = 0;
};

std::string status_name(int status)
{
    switch (status) {
    case 0: return "PASS";
    case 1: return "FAIL";
    case 2: return "TIMEOUT";
    case 3: return "NOTRUN";
    default: return "PRECONDITION_FAILED";
    }
}

void parse_report(std::string_view report, TestResult& result)
{
    for (std::string const& line : split(report, '\n')) {
        std::vector<std::string> const fields = split(line, '\t');
        if (fields.size() >= 3 && fields[0] == "harness") {
            result.completed = true;
            result.harness_status = std::atoi(fields[1].c_str());
            result.harness_message = unescape_field(fields[2]);
        } else if (fields.size() >= 4 && fields[0] == "test") {
            result.subtests.push_back(SubtestResult { unescape_field(fields[2]), std::atoi(fields[1].c_str()), unescape_field(fields[3]) });
        }
    }
}

// Whether the test's markup declares <meta name="timeout" content="long">, in
// any case, its values quoted or not. Read from the bytes, since the test's
// scripts run while the page parses.
bool declares_long_timeout(std::string_view body)
{
    std::string lower(body);
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    auto const has_attribute = [](std::string_view tag, std::string_view name, std::string_view value) {
        for (std::string_view const quote : { "", "\"", "'" }) {
            std::string const needle = std::string(name) + "=" + std::string(quote) + std::string(value);
            std::size_t const at = tag.find(needle);
            if (at == std::string_view::npos)
                continue;
            std::size_t const after = at + needle.size();
            if (after == tag.size() || !std::isalnum(static_cast<unsigned char>(tag[after])))
                return true;
        }
        return false;
    };
    for (std::size_t at = lower.find("<meta"); at != std::string::npos; at = lower.find("<meta", at + 5)) {
        std::size_t const end = lower.find('>', at);
        std::string_view const tag = std::string_view(lower).substr(at, end == std::string::npos ? std::string_view::npos : end - at);
        if (has_attribute(tag, "name", "timeout") && has_attribute(tag, "content", "long"))
            return true;
    }
    return false;
}

TestResult run_test(Server const& server, std::string const& id)
{
    TestResult result;
    auto const started = std::chrono::steady_clock::now();
    std::optional<net::Url> const url = Server::url_for(id);
    std::optional<Served> const page = url ? server.serve(*url) : std::nullopt;
    if (!page) {
        result.harness_message = "the test could not be served";
        return result;
    }
    auto const deadline = declares_long_timeout(page->body) ? long_test_deadline : test_deadline;
    char const* const trace_env = std::getenv("SASHFOLD_WPT_TRACE");
    bool const trace = trace_env != nullptr;
    bool const deep = trace && std::atoi(trace_env) >= 2; // the event loop and every fetch too
    if (trace)
        std::cerr << "  run " << id << "\n";
    Network network(server, id);
    css::MediaContext const media { static_cast<float>(viewport_width), static_cast<float>(viewport_height) };
    auto const fetch_sheet = [&](net::Url const& target, std::string_view) -> std::optional<css::FetchedSheet> {
        // A data: URL (a sheet's font, a script's FontFace) is its own content.
        if (target.scheme == "data") {
            std::optional<net::DataUrlPayload> payload = net::parse_data_url(target);
            if (!payload)
                return std::nullopt;
            return css::FetchedSheet { std::move(payload->bytes), payload->mime_type };
        }
        net::FetchResult got = network.fetch(target, {}, {}).result;
        if (!got.response || got.response->status < 200 || got.response->status > 299)
            return std::nullopt;
        std::string const* const type = net::find_header(got.response->headers, "Content-Type");
        return css::FetchedSheet { std::move(got.response->body), type ? *type : std::string() };
    };
    // What a frame shows, a form posted into it among it.
    auto const frame_answer = [&](net::Url const& target, net::RequestGuard const& guard, net::PostedForm const* form) -> std::optional<ui::FrameResponse> {
        net::ResourceRequest request;
        request.headers.push_back({ "Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8" });
        if (form) {
            request.method = "POST";
            request.body = form->body;
            request.headers.push_back({ "Content-Type", form->content_type });
            if (!form->origin.empty())
                request.headers.push_back({ "Origin", form->origin });
        }
        Network::Answer came = network.fetch(target, request, guard);
        net::FetchResult got = std::move(came.result);
        if (deep)
            std::cerr << "    " << id << " ~ frame " << target.serialize() << (got.response ? " " + std::to_string(got.response->status) : " " + got.error) << "\n";
        if (!got.response)
            return std::nullopt;
        net::FetchResponse& response = *got.response;
        std::string const* const type = net::find_header(response.headers, "Content-Type");
        // (The fragment is the asker's own.)
        net::Url shown = response.final_url;
        if (!shown.fragment)
            shown.fragment = target.fragment;
        return ui::FrameResponse { std::move(response.body), type ? *type : std::string("text/html"), std::move(shown), std::move(response.headers), response.status,
            came.endless ? std::numeric_limits<double>::infinity() : came.delay };
    };
    ui::FrameFetcher const frame_fetcher = [&](net::Url const& target, net::Url const&, net::ResourceKind,
                                              net::RequestGuard const& guard, dom::Element const*) { return frame_answer(target, guard, nullptr); };
    auto document = std::make_unique<dom::Document>();
    bindings::LayoutOracle oracle(*document, *url, fetch_sheet, media);
    double clock = 0;
    // What is on its way over the network, and when it comes.
    struct Arrival {
        double due = 0;
        std::function<void()> bring;
    };
    std::vector<Arrival> arrivals;
    auto const bring_arrivals = [&] {
        bool any = false;
        for (std::size_t i = 0; i < arrivals.size();) {
            if (arrivals[i].due > clock) {
                ++i;
                continue;
            }
            Arrival const come = std::move(arrivals[i]);
            arrivals.erase(arrivals.begin() + static_cast<std::ptrdiff_t>(i));
            come.bring();
            any = true;
        }
        return any;
    };
    std::optional<std::string> report;
    bool stopped = false;
    // The test's virtual authenticators, and the Web Authentication
    // ceremonies its pages start on them; they outlive the realm.
    test::VirtualAuthenticators authenticators;
    bindings::HostHooks hooks;
    // Many tests run at once in this process, all of one origin: a partition
    // each, or one would find the locks another holds.
    hooks.storage_partition = id;
    std::map<std::string, bindings::StorageArea> local_areas;
    std::map<std::string, bindings::StorageArea> session_areas;
    hooks.local_storage = [&local_areas](std::string const& asked) { return &local_areas[asked]; };
    hooks.session_storage = [&session_areas](std::string const& asked) { return &session_areas[asked]; };
    // The reader's acts are the driver's, which the realm sees for itself.
    // Sound may start unasked, as every engine's runs of the suite allow.
    hooks.user_activation = [] { return false; };
    // A page that asks for a camera or a microphone is given it, unless the
    // test has said that the reader refuses; both are the virtual ones.
    std::map<std::string, int, std::less<>> permissions { { "autoplay", 1 }, { "popups", 1 }, { "camera", 0 }, { "microphone", 0 } };
    bool permissions_moved = false;
    hooks.site_permission = [&permissions](std::string_view permission) {
        auto const said = permissions.find(permission);
        return said == permissions.end() ? 0 : said->second;
    };
    hooks.capture = platform::virtual_capture_devices([&clock] { return clock; });
    hooks.ask_capture = [&permissions](bindings::CaptureAsk const& ask, std::function<void(std::optional<bool>)> done) {
        if (ask.camera)
            permissions["camera"] = 1;
        if (ask.microphone)
            permissions["microphone"] = 1;
        done(true);
    };
    hooks.permissions_policy = net::joined_header(page->headers, "permissions-policy");
    hooks.security_key_ceremony = [&authenticators](bindings::HostHooks::SecurityKeyAsk const&, auth::Request const& request,
                                      std::function<void(auth::Outcome)> done) { return authenticators.start(request, std::move(done)); };
    hooks.cancel_security_key_ceremony = [&authenticators](std::uint64_t ceremony, bool by_page) { authenticators.cancel(ceremony, by_page); };
    // The page's Content Security Policy, as a browser keeps one: the
    // headers its .headers file gives, and its <meta> elements' as they
    // appear.
    net::ContentSecurityPolicy page_policy(*url);
    for (net::Header const& header : page->headers) {
        std::string const name = lowercased(header.name);
        if (name == "content-security-policy" || name == "content-security-policy-report-only")
            page_policy.add_header(header.value, name == "content-security-policy-report-only");
    }
    page_policy.set_cross_origin_policies(page->headers);
    hooks.cross_origin_isolated = net::cross_origin_isolated(page_policy.opener_policy(), page_policy.embedder_policy(), *url);
    hooks.policy = &page_policy;
    hooks.fetch_script = [&](net::Url const& target, net::RequestGuard const& guard) -> std::optional<bindings::FetchedScript> {
        net::FetchResult got = network.fetch(target, {}, guard).result;
        bool const had = got.response && got.response->status >= 200 && got.response->status <= 299;
        if (deep)
            std::cerr << "    " << id << " ~ script " << target.serialize() << (had ? " served" : " not found") << "\n";
        if (!had)
            return std::nullopt;
        std::string const* const type = net::find_header(got.response->headers, "Content-Type");
        return bindings::FetchedScript(std::string(got.response->body.begin(), got.response->body.end()), type ? *type : std::string());
    };
    hooks.fetch_resource = [&](net::Url const& target, net::ResourceRequest const& request, net::RequestGuard const& guard) -> net::FetchResult {
        if (deep)
            std::cerr << "    " << id << " ~ fetch " << request.method << " " << target.serialize() << "\n";
        Network::Answer came = network.fetch(target, request, guard);
        came.result.late_by = came.endless ? std::numeric_limits<double>::infinity() : came.delay;
        return std::move(came.result);
    };
    hooks.cookie_get = [&network](net::Url const& asker, net::Url const* first_party) {
        return network.cookies().cookie_header(asker, first_party, std::time(nullptr), true);
    };
    hooks.cookie_set = [&network](net::Url const& asker, net::Url const* first_party, std::string_view line) {
        network.cookies().store(asker, first_party, { net::Header { "Set-Cookie", std::string(line) } }, std::time(nullptr), true);
    };
    // A request a script does not stand still for is answered when what holds
    // the answer back has passed on the test's clock; an endless one never is.
    hooks.background_on_this_thread = true;
    hooks.fetch_in_background = [&](net::Url const& target, net::ResourceRequest const& request, net::RequestGuard const& guard,
                                    std::function<void(net::FetchResult const&)> done) {
        if (deep)
            std::cerr << "    " << id << " ~ fetch " << request.method << " " << target.serialize() << " (in the background)\n";
        Network::Answer answer = network.fetch(target, request, guard);
        if (!answer.endless)
            arrivals.push_back({ clock + answer.delay, [done = std::move(done), result = std::move(answer.result)] { done(result); } });
        return true;
    };
    // (A script that stands and asks the time over and over is waiting for
    // it to pass: after so many asks in one turn of the loop, it does.)
    int asked_the_time = 0;
    hooks.now = [&clock, &asked_the_time] {
        if (++asked_the_time > 20000)
            clock += 0.05;
        return clock;
    };
    // A test makes no sound: a page's media plays into a device that hears
    // on the test's own clock, as a headless render's does. Without it a
    // media test with a sound track opened the machine's speakers.
    hooks.open_audio = [&clock](platform::AudioFormat const& format, std::string&) {
        return platform::open_virtual_audio(format, [&clock] { return clock; });
    };
    hooks.should_stop = [&] {
        if (std::chrono::steady_clock::now() - started > deadline)
            stopped = true;
        return stopped;
    };
    oracle.install(hooks);
    hooks.scrolls_itself = true;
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
        if (level == "log" && message.starts_with(results_marker)) {
            report = std::string(message.substr(results_marker.size()));
            return;
        }
        if (trace)
            std::cerr << "    " << id << " console." << level << ": " << message << "\n";
        if (!report && level == "error" && result.harness_message.empty())
            result.harness_message = std::string(message);
    };
    if (deep)
        hooks.trace = [&](std::string_view message) { std::cerr << "    " << id << " ~ " << message << "\n"; };
    hooks.viewport_width = media.width;
    hooks.viewport_height = media.height;
    hooks.user_agent = "Mozilla/5.0 (X11; Linux x86_64) Sashfold/0.0 wpt";
    hooks.image_decodes = [](std::vector<std::uint8_t> const& bytes) { return ui::decode_image_bytes(bytes).has_value(); };
    hooks.hosts_windows = true;
    hooks.frame_document = [&](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                               std::vector<bindings::FrameAncestor> const& ancestors, std::optional<net::Url> const& target) {
        return ui::frame_document_for(iframe, base, policy, ancestors, target, frame_fetcher);
    };
    hooks.posted_frame_document = [&](dom::Element const& iframe, net::Url const& base, net::ContentSecurityPolicy* policy,
                                      std::vector<bindings::FrameAncestor> const& ancestors, net::Url const& target, net::PostedForm const& form) {
        return ui::frame_document_for(iframe, base, policy, ancestors, target,
            [&](net::Url const& asked, net::Url const&, net::ResourceKind, net::RequestGuard const& guard, dom::Element const*) {
                return frame_answer(asked, guard, &form);
            });
    };
    auto realm = std::make_unique<bindings::Realm>(*document, *url, std::move(hooks));
    oracle.set_realm(realm.get());
    // The accessibility model, made when a test first asks it something.
    a11y::OracleSource accessibility_source(oracle, realm.get());
    std::unique_ptr<a11y::Tree> accessibility;
    // The keys and the pointer a test asks for, carried out between the
    // page's tasks; a tick's duration moves the test's clock.
    bindings::InputDriver::Host driver_host;
    driver_host.wait = [&clock](double ms) { clock += ms; };
    driver_host.caret_at = [&oracle](float x, float y, dom::Node const* within) {
        std::lock_guard<std::mutex> const lock(layout_mutex);
        return oracle.caret_at(x, y, within);
    };
    bindings::InputDriver driver(*realm, std::move(driver_host));
    realm->install_automation([&](std::string_view command, dom::Node* node, std::string_view argument) -> std::optional<std::string> {
        if (command.starts_with("webauthn."))
            return authenticators.command(command.substr(9), argument);
        if (command.starts_with("permission.")) {
            auto const named = permissions.find(command.substr(11));
            if (named == permissions.end())
                return std::nullopt;
            named->second = argument == "granted" ? 1 : argument == "denied" ? -1 : 0;
            permissions_moved = true;
            return std::string();
        }
        if (std::optional<std::string> answer = driver.command(command, node, argument))
            return answer;
        std::lock_guard<std::mutex> const lock(layout_mutex);
        if (!accessibility)
            accessibility = std::make_unique<a11y::Tree>(*document, &accessibility_source);
        return a11y::automation_answer(accessibility->semantics(), accessibility.get(), command, node, argument);
    });
    realm->parse_document(page->body, page->content_type);
    realm->document_parsed();
    // The event loop on a virtual clock: the tasks and due timers, then the
    // clock moved to the next timer, until the harness reports, nothing is
    // pending, or the wall-clock deadline passes.
    for (int pump = 0; pump < max_pumps && !report && !stopped; ++pump) {
        asked_the_time = 0;
        bool ran = bring_arrivals();
        if (std::exchange(permissions_moved, false)) {
            realm->permissions_changed();
            ran = true;
        }
        ran = realm->run_pending() || ran;
        // The actions a test asked for: one tick, in a task of its own, then
        // the page's tasks again; its promise is settled after the last, as
        // a driver's round trip would.
        if (driver.busy() && !report && !stopped && !realm->interpreter().terminated()) {
            driver.step();
            ran = true;
        }
        if (report || stopped || realm->interpreter().terminated())
            break;
        if (std::chrono::steady_clock::now() - started > deadline) {
            stopped = true;
            break;
        }
        // The sheets a script put in the page are read, and their links
        // and style elements told so, without waiting for a measurement.
        if (!ran) {
            std::lock_guard<std::mutex> const lock(layout_mutex);
            ran = oracle.announce_sheets();
        }
        if (ran)
            continue;
        // A Web Authentication ceremony at work on a virtual authenticator
        // answers in real time: it is waited for before the page's clock
        // jumps to its next timer (the request's own timeout among them).
        if (authenticators.busy()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        // So are a video's pictures, decoded on threads of their own.
        realm->settle_video(2000);
        std::optional<double> due = realm->next_timer_due();
        for (Arrival const& coming : arrivals)
            due = std::min(due.value_or(coming.due), coming.due);
        if (!due)
            break;
        clock = std::max(clock, *due);
    }
    if (report) {
        parse_report(*report, result);
    } else if (result.harness_message.empty()) {
        result.harness_message = stopped ? "the deadline passed before the harness reported"
                                         : "the harness never reported: nothing left to run";
    }
    realm.reset();
    result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    if (trace)
        std::cerr << "  done " << id << " " << result.seconds << " s\n";
    return result;
}

// --- Scores and reports ------------------------------------------------------------------

struct DirectoryScore {
    std::string path;
    long passed = 0; // subtests
    long total = 0;
    long files = 0;
    long completed = 0; // files the harness reported on
};

void write_json(std::filesystem::path const& path, std::vector<DirectoryScore> const& scores,
    long passed, long total, long files, long completed, std::string const& revision)
{
    std::ofstream out(path, std::ios::binary);
    out << "{\n  \"revision\": \"" << json_escaped(revision) << "\",\n  \"date\": \"" << today()
        << "\",\n  \"passed\": " << passed << ",\n  \"total\": " << total << ",\n  \"files\": " << files
        << ",\n  \"completed\": " << completed << ",\n  \"directories\": [\n";
    for (std::size_t i = 0; i < scores.size(); ++i) {
        out << "    { \"path\": \"" << json_escaped(scores[i].path) << "\", \"passed\": " << scores[i].passed
            << ", \"total\": " << scores[i].total << ", \"files\": " << scores[i].files << ", \"completed\": "
            << scores[i].completed << " }" << (i + 1 < scores.size() ? "," : "") << "\n";
    }
    out << "  ]\n}\n";
}

void write_html(std::filesystem::path const& path, std::vector<DirectoryScore> const& scores,
    long passed, long total, long files, long completed, std::string const& revision)
{
    std::ofstream out(path, std::ios::binary);
    out << "<!doctype html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
           "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
           "<title>Sashfold — Web Platform Tests, scripted</title>\n"
           "<meta name=\"description\" content=\"Sashfold's pass rate on the Web Platform Tests' testharness.js tests, by directory.\">\n"
           "<link rel=\"icon\" type=\"image/png\" href=\"icon-160.png\">\n"
           "<link rel=\"canonical\" href=\"https://sashfold.com/wpt-harness.html\">\n"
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
           "          border-radius: 10px; padding: 14px 20px; margin: 8px 12px 20px 0; }\n"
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
           "<h1>Web Platform Tests, scripted</h1>\n"
           "<p>Sashfold's pass rate on the <em>testharness.js</em> tests of the <a href=\"https://github.com/web-platform-tests/wpt\">Web Platform Tests</a> — "
           "the tests written as scripts, each file holding many subtests that assert what the DOM, the window and the "
           "event loop do. Every test is loaded by Sashfold itself, headless, from the suite's own files, its scripts run "
           "and its event loop pumped until the harness reports; the verdicts are the harness's own. The unit counted is "
           "the subtest, as the suite's dashboards count them.</p>\n";
    out << "<div class=\"stat\"><span class=\"big\">" << passed << " / " << total << "</span><span class=\"what\">subtests passing — "
        << percent_of(passed, total) << "</span></div>\n";
    out << "<div class=\"stat\"><span class=\"big\">" << completed << " / " << files << "</span><span class=\"what\">test files the harness reported on</span></div>\n";
    out << "<table>\n<thead><tr><th>Directory</th><th></th><th>Subtests</th><th>Rate</th><th>Files</th></tr></thead>\n<tbody>\n";
    for (DirectoryScore const& score : scores) {
        int const width = score.total == 0 ? 0 : static_cast<int>(100 * score.passed / score.total);
        out << "<tr><td><code>" << html_escaped(score.path) << "</code></td><td><div class=\"bar\"><span style=\"width: "
            << width << "%\"></span></div></td><td class=\"num\">" << score.passed << " / " << score.total
            << "</td><td class=\"num\">" << percent_of(score.passed, score.total) << "</td><td class=\"num\">"
            << score.completed << " / " << score.files << "</td></tr>\n";
    }
    out << "</tbody>\n</table>\n";
    out << "<p class=\"muted\">Scored " << today() << " against WPT revision <code>" << html_escaped(revision.substr(0, 12))
        << "</code>. The subtests counted are those the harness reported: a test file whose harness never reports "
           "— a script the engine cannot run, a wait on a server the runner does not have — contributes none, and the "
           "files column says how many did. Every host of the suite is served from the same checkout, nothing touches "
           "the network, and no server-side handler runs. A committed baseline names every passing subtest, and one that "
           "stops passing is a regression. CI does not run this suite: the directories a change touches are run "
           "locally before it is pushed.</p>\n"
           "</main>\n</body>\n</html>\n";
}

void usage(char const* program)
{
    std::cerr << "usage: " << program
              << " <wpt-checkout> <directories-file> <baseline-folder> [--update] [--only <text>]\n"
                 "       [--json <file>] [--html <file>] [--revision <file>] [--print <n>] [--jobs <n>]\n"
                 "       [--hang <seconds>] [--messages <n>] [--files <n>] [--accept-losses] [--failures <file>]\n";
}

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
    std::filesystem::path const baseline_folder = argv[3];
    if (std::error_code error; std::filesystem::is_regular_file(baseline_folder, error)) {
        std::cerr << baseline_folder.string() << " is a file: the baseline is a folder of lists, one for each directory\n";
        return 2;
    }
    bool update = false;
    std::string only;
    std::string json_path;
    std::string html_path;
    std::string revision_file;
    int max_printed = 20;
    if (char const* env = std::getenv("SASHFOLD_PRINT_FAILURES"))
        max_printed = std::atoi(env);
    // Half the processors this run may use — not half the machine's: a run
    // kept to eight of thirty-two (taskset, a container's quota) that
    // started sixteen tests at once ran each at half speed, and the tests
    // with a deadline in real time lost to it.
    unsigned processors = std::thread::hardware_concurrency();
#if defined(__linux__)
    if (cpu_set_t allowed; sched_getaffinity(0, sizeof allowed, &allowed) == 0)
        processors = static_cast<unsigned>(CPU_COUNT(&allowed));
#endif
    int jobs = static_cast<int>(std::max(1u, processors / 2));
    long hang_seconds = 90L * deadline_multiplier; // past the long deadline
    int messages = 0;
    int files_ranked = 0;
    bool accept_losses = false;
    std::string failures_path;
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
        else if (arg == "--print") {
            std::string text;
            value(text);
            max_printed = std::atoi(text.c_str());
        } else if (arg == "--jobs") {
            std::string text;
            value(text);
            jobs = std::max(1, std::atoi(text.c_str()));
        } else if (arg == "--hang") {
            std::string text;
            value(text);
            hang_seconds = std::max(1L, std::atol(text.c_str()));
        } else if (arg == "--messages") {
            std::string text;
            value(text);
            messages = std::atoi(text.c_str());
        } else if (arg == "--files") {
            std::string text;
            value(text);
            files_ranked = std::atoi(text.c_str());
        } else if (arg == "--accept-losses") {
            accept_losses = true;
        } else if (arg == "--failures") {
            value(failures_path);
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

    auto const started = std::chrono::steady_clock::now();
    std::vector<std::pair<std::string, std::size_t>> tests; // id, directory index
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
            for (std::string& id : test_ids_for(root, rel))
                tests.emplace_back(std::move(id), d);
        }
    }
    std::sort(tests.begin(), tests.end());
    if (tests.empty()) {
        std::cerr << "no testharness tests found\n";
        return 2;
    }
    auto const discovered = std::chrono::steady_clock::now();
    std::cout << tests.size() << " testharness tests under " << directories.size() << " directories ("
              << static_cast<long>(std::chrono::duration<double>(discovered - started).count()) << " s to find)\n";

    text::FontManager::instance().set_system_fonts(false);
    std::filesystem::path const ahem = root / "fonts" / "Ahem.ttf";
    if (std::filesystem::exists(ahem))
        text::FontManager::instance().add_font_file(ahem.string());
    // The suite's own proportional face is the page's sans-serif and serif, as
    // it is where the suite's pictures are drawn.
    for (std::string_view const name : { "Lato-Medium.ttf", "Lato-Bold.ttf" }) {
        if (std::filesystem::path const face = ahem.parent_path() / name; std::filesystem::exists(face))
            text::FontManager::instance().add_font_file(face.string(), "the suite's sans-serif");
    }
    text::FontManager::instance().set_generic_families("the suite's sans-serif", "the suite's sans-serif", "");

    Server const server(root);
    std::vector<DirectoryScore> scores;
    for (std::string const& directory : directories)
        scores.push_back(DirectoryScore { directory });
    std::set<std::string> passing; // "id\tescaped subtest name"
    std::set<std::string> files_seen;
    std::vector<std::pair<std::string, std::string>> incomplete; // id, why
    std::vector<std::pair<std::string, std::string>> failures; // "id › name", message
    // The tests run `jobs` at a time, each in a realm of its own; the
    // results are read off in order afterwards. A watchdog names any test
    // running past the hang limit and aborts: the script deadline cannot stop
    // a hang in the engine's own code, and a silent kill names nothing.
    std::vector<TestResult> results(tests.size());
    {
        std::atomic<std::size_t> next { 0 };
        std::atomic<std::size_t> finished { 0 };
        std::vector<std::atomic<long>> running(static_cast<std::size_t>(jobs)); // test index + 1, 0 = idle
        std::vector<std::atomic<long>> since(static_cast<std::size_t>(jobs)); // seconds into the run
        auto const run_started = std::chrono::steady_clock::now();
        auto const seconds_now = [&] {
            return static_cast<long>(std::chrono::duration<double>(std::chrono::steady_clock::now() - run_started).count());
        };
        std::atomic<bool> all_done { false };
        std::thread watchdog([&] {
            while (!all_done) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                for (std::size_t w = 0; w < running.size(); ++w) {
                    long const index = running[w];
                    if (index > 0 && seconds_now() - since[w] > hang_seconds) {
                        std::cerr << "HANG: " << tests[static_cast<std::size_t>(index - 1)].first << " has run for more than "
                                  << hang_seconds << " s; the engine is stuck outside script (run it alone under a debugger)\n";
                        std::abort();
                    }
                }
            }
        });
        // Each worker runs whole pages, their script and their layout, as the
        // browser's page thread does, and on a stack of that thread's size: on
        // the platform's default a page that nests a thousand boxes, or a
        // script that recurses as deep as a page may, would end the run.
        std::vector<platform::ScriptThread> workers;
        workers.reserve(static_cast<std::size_t>(jobs));
        for (int w = 0; w < jobs; ++w) {
            workers.emplace_back([&, w] {
                for (;;) {
                    std::size_t const i = next.fetch_add(1);
                    if (i >= tests.size())
                        return;
                    since[static_cast<std::size_t>(w)] = seconds_now();
                    running[static_cast<std::size_t>(w)] = static_cast<long>(i) + 1;
                    results[i] = run_test(server, tests[i].first);
                    running[static_cast<std::size_t>(w)] = 0;
                    std::size_t const count = finished.fetch_add(1) + 1;
                    if (count % 200 == 0)
                        std::cerr << "  " << count << " / " << tests.size() << "\n";
                }
            });
        }
        for (platform::ScriptThread& worker : workers)
            worker.join();
        all_done = true;
        watchdog.join();
    }
    for (std::size_t i = 0; i < tests.size(); ++i) {
        std::string const& id = tests[i].first;
        TestResult const& result = results[i];
        DirectoryScore& score = scores[tests[i].second];
        ++score.files;
        files_seen.insert(id);
        if (result.completed)
            ++score.completed;
        else
            incomplete.emplace_back(id, result.harness_message);
        for (SubtestResult const& subtest : result.subtests) {
            ++score.total;
            if (subtest.status == 0) {
                ++score.passed;
                passing.insert(id + "\t" + escape_field(subtest.name));
            } else {
                failures.emplace_back(id + " \xe2\x80\xba " + subtest.name, status_name(subtest.status) + (subtest.message.empty() ? "" : ": " + subtest.message));
            }
        }
        if (result.completed && result.harness_status != 0)
            failures.emplace_back(id + " \xe2\x80\xba (harness)", (result.harness_status == 1 ? "ERROR: " : result.harness_status == 2 ? "TIMEOUT: " : "PRECONDITION FAILED: ") + result.harness_message);
    }
    auto const elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - discovered).count();

    long passed = 0;
    long total = 0;
    long files = 0;
    long completed = 0;
    for (DirectoryScore const& score : scores) {
        std::printf("  %-52s %6ld / %6ld  %6s   files %4ld / %4ld\n", score.path.c_str(), score.passed, score.total,
            percent_of(score.passed, score.total).c_str(), score.completed, score.files);
        passed += score.passed;
        total += score.total;
        files += score.files;
        completed += score.completed;
    }
    std::printf("wpt testharness: %ld / %ld subtests (%s) in %ld files, %ld reported, %.0f s\n", passed, total,
        percent_of(passed, total).c_str(), files, completed, elapsed);
    // The failure messages that recur most: the missing piece worth the most
    // subtests is at the top of this list.
    if (messages > 0) {
        std::map<std::string, long> counts;
        for (auto const& [name, message] : failures)
            ++counts[message];
        std::vector<std::pair<long, std::string>> common;
        for (auto const& [message, count] : counts)
            common.emplace_back(count, message);
        std::sort(common.begin(), common.end(), [](auto const& a, auto const& b) { return a.first > b.first; });
        for (std::size_t i = 0; i < common.size() && i < static_cast<std::size_t>(messages); ++i)
            std::printf("  %6ld  %s\n", common[i].first, common[i].second.substr(0, 160).c_str());
    }
    // The files that fail the most subtests, each with the message that
    // recurs most in it: where one missing piece stops a whole file.
    if (files_ranked > 0) {
        std::map<std::string, std::pair<long, std::map<std::string, long>>> by_file;
        for (auto const& [name, message] : failures) {
            std::string const file = name.substr(0, name.find(" \xe2\x80\xba "));
            auto& entry = by_file[file];
            ++entry.first;
            ++entry.second[message];
        }
        std::vector<std::pair<long, std::string>> ranked;
        for (auto const& [file, entry] : by_file)
            ranked.emplace_back(entry.first, file);
        std::sort(ranked.begin(), ranked.end(), [](auto const& a, auto const& b) { return a.first > b.first; });
        for (std::size_t i = 0; i < ranked.size() && i < static_cast<std::size_t>(files_ranked); ++i) {
            auto const& entry = by_file[ranked[i].second];
            std::string top;
            long top_count = 0;
            for (auto const& [message, count] : entry.second) {
                if (count > top_count) {
                    top = message;
                    top_count = count;
                }
            }
            std::printf("  %5ld  %s \xe2\x80\x94 %s\n", ranked[i].first, ranked[i].second.c_str(), top.substr(0, 110).c_str());
        }
    }
    // The slowest tests, named: a test at the deadline is a hang to look at.
    std::vector<std::pair<double, std::string>> slowest;
    for (std::size_t i = 0; i < tests.size(); ++i)
        slowest.emplace_back(results[i].seconds, tests[i].first);
    std::sort(slowest.begin(), slowest.end(), [](auto const& a, auto const& b) { return a.first > b.first; });
    for (std::size_t i = 0; i < slowest.size() && i < 10 && slowest[i].first >= 1.0; ++i)
        std::printf("  slow %5.1f s  %s\n", slowest[i].first, slowest[i].second.c_str());
    int printed = 0;
    for (auto const& [id, why] : incomplete) {
        if (printed++ >= max_printed)
            break;
        std::cout << "  NO REPORT " << id << ": " << why << "\n";
    }
    for (auto const& [name, message] : failures) {
        if (printed++ >= max_printed)
            break;
        std::cout << "  FAIL " << name << ": " << message << "\n";
    }
    if (printed > max_printed)
        std::cout << "  (" << (incomplete.size() + failures.size() - static_cast<std::size_t>(max_printed))
                  << " more; SASHFOLD_PRINT_FAILURES=n or --print n shows them)\n";
    if (!json_path.empty())
        write_json(json_path, scores, passed, total, files, completed, revision);
    if (!html_path.empty())
        write_html(html_path, scores, passed, total, files, completed, revision);
    // One row per file and one per subtest that did not pass, for grouping
    // the failures by cause and joining a browser's counts (tools/wpt-gaps.sh):
    //   file <id> <passed> <reported> <completed 0|1> <harness status> <harness message>
    //   fail <id> <subtest> <status> <message>
    if (!failures_path.empty()) {
        std::ofstream out(failures_path, std::ios::binary);
        for (std::size_t i = 0; i < tests.size(); ++i) {
            TestResult const& result = results[i];
            long file_passed = 0;
            for (SubtestResult const& subtest : result.subtests)
                file_passed += subtest.status == 0 ? 1 : 0;
            char const* const harness = !result.completed  ? "NO_REPORT"
                : result.harness_status == 0               ? "OK"
                : result.harness_status == 1               ? "ERROR"
                : result.harness_status == 2               ? "TIMEOUT"
                                                           : "PRECONDITION_FAILED";
            out << "file\t" << tests[i].first << '\t' << file_passed << '\t' << result.subtests.size() << '\t'
                << (result.completed ? 1 : 0) << '\t' << harness << '\t' << escape_field(result.harness_message) << '\n';
            for (SubtestResult const& subtest : result.subtests) {
                if (subtest.status != 0)
                    out << "fail\t" << tests[i].first << '\t' << escape_field(subtest.name) << '\t'
                        << status_name(subtest.status) << '\t' << escape_field(subtest.message) << '\n';
            }
        }
        if (!out) {
            std::cerr << "could not write " << failures_path << "\n";
            return 1;
        }
    }

    // The baseline: every subtest that passed when it was last blessed. With
    // --only the run is partial, so the verdict is informational.
    std::set<std::string> const baseline = read_baseline(baseline_folder);
    // A baseline that reads as empty would hold anything: only a first bless
    // may start from nothing.
    if (baseline.empty() && !update) {
        std::cerr << "no baseline in " << baseline_folder.string() << " (bless one with --update)\n";
        return 2;
    }
    std::vector<std::string> regressions;
    long gone = 0;
    for (std::string const& line : baseline) {
        if (passing.contains(line))
            continue;
        std::string const id = line.substr(0, line.find('\t'));
        if (!files_seen.contains(id) && (only.empty() || !std::filesystem::exists(root / id)))
            ++gone;
        else if (only.empty() || id.find(only) != std::string::npos)
            regressions.push_back(line);
    }
    std::vector<std::string> new_passes;
    for (std::string const& line : passing) {
        if (!baseline.contains(line))
            new_passes.push_back(line);
    }
    if (update) {
        if (!only.empty()) {
            std::cerr << "--update needs the whole run, not --only\n";
            return 2;
        }
        // A bless never drops a passing subtest unread: the losses are
        // named, and go only when accepted by name of the flag.
        if (!regressions.empty() && !accept_losses) {
            std::cerr << "REFUSED: --update would drop " << regressions.size()
                      << " subtest(s) that passed before; read them, and --accept-losses if they are to go:\n";
            for (std::string const& line : regressions)
                std::cerr << "  lost " << line << "\n";
            return 1;
        }
        for (std::size_t i = 0; i < new_passes.size() && i < 40; ++i)
            std::cout << "  won " << new_passes[i] << "\n";
        if (new_passes.size() > 40)
            std::cout << "  (" << (new_passes.size() - 40) << " more won)\n";
        for (std::string const& line : regressions)
            std::cout << "  lost " << line << "\n";
        std::map<std::string, std::size_t> directory_of;
        for (auto const& [id, d] : tests)
            directory_of.emplace(id, d);
        if (!write_baseline(baseline_folder, directories, directory_of, passing))
            return 1;
        std::cout << "blessed " << passing.size() << " passing subtests into " << baseline_folder.string() << " ("
                  << new_passes.size() << " won, " << regressions.size() << " lost)\n";
        return 0;
    }
    if (!only.empty()) {
        std::cout << "(partial run: the baseline is not enforced)\n";
        return 0;
    }
    if (!regressions.empty()) {
        std::cerr << "REGRESSION: " << regressions.size() << " subtest(s) in the baseline no longer pass:\n";
        for (std::string const& line : regressions)
            std::cerr << "  " << line << "\n";
        return 1;
    }
    if (gone > 0)
        std::cout << gone << " baseline subtest(s) are no longer in the checkout (a different revision?)\n";
    if (!new_passes.empty())
        std::cout << "RATCHET: " << new_passes.size() << " new pass(es) — bless them with --update\n";
    std::cout << "baseline held: " << (baseline.size() - static_cast<std::size_t>(gone)) << " subtests still pass\n";
    return 0;
}
