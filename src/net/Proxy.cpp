#include "net/Proxy.h"

#include "core/Base64.h"
#include "net/Http.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <mutex>
#include <span>
#include <utility>

namespace sashfold::net {

namespace {

std::string lowered(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string_view trimmed(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n'))
        text.remove_suffix(1);
    return text;
}

std::optional<std::uint16_t> port_of(std::string_view text)
{
    if (text.empty() || text.size() > 5)
        return std::nullopt;
    unsigned value = 0;
    for (char const c : text) {
        if (c < '0' || c > '9')
            return std::nullopt;
        value = value * 10 + static_cast<unsigned>(c - '0');
    }
    if (value == 0 || value > 65535)
        return std::nullopt;
    return static_cast<std::uint16_t>(value);
}

std::uint16_t usual_port(ProxyServer::Kind kind)
{
    switch (kind) {
    case ProxyServer::Kind::Https:
        return 443;
    case ProxyServer::Kind::Socks4:
    case ProxyServer::Kind::Socks5:
        return 1080;
    default:
        return 80;
    }
}

// "host", "host:port", "[v6]", "[v6]:port" into a host without brackets
// and a port (0 for none said).
bool split_host_port(std::string_view text, std::string& host, std::uint16_t& port)
{
    port = 0;
    if (text.empty())
        return false;
    std::string_view rest;
    if (text.front() == '[') {
        std::size_t const close = text.find(']');
        if (close == std::string_view::npos || close == 1)
            return false;
        host = lowered(text.substr(1, close - 1));
        rest = text.substr(close + 1);
        if (!rest.empty() && rest.front() != ':')
            return false;
    } else {
        std::size_t const colon = text.rfind(':');
        // (More than one colon and no brackets is an IPv6 address alone.)
        if (colon != std::string_view::npos && text.find(':') != colon) {
            host = lowered(text);
            return true;
        }
        host = lowered(text.substr(0, colon));
        rest = colon == std::string_view::npos ? std::string_view() : text.substr(colon);
    }
    if (host.empty() || host.find_first_of(" /\\@?#") != std::string::npos)
        return false;
    if (!rest.empty()) {
        std::optional<std::uint16_t> const said = port_of(rest.substr(1));
        if (!said)
            return false;
        port = *said;
    }
    return true;
}

std::string percent_decoded(std::string_view text)
{
    auto const digit = [](char c) -> int {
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
        if (text[i] == '%' && i + 2 < text.size() && digit(text[i + 1]) >= 0 && digit(text[i + 2]) >= 0) {
            out.push_back(static_cast<char>(digit(text[i + 1]) * 16 + digit(text[i + 2])));
            i += 2;
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

// An address as four or sixteen bytes; nothing for a name.
std::optional<std::vector<std::uint8_t>> address_bytes(std::string_view host)
{
    if (host.find(':') == std::string_view::npos) {
        std::vector<std::uint8_t> out;
        std::size_t at = 0;
        while (at <= host.size()) {
            std::size_t const dot = std::min(host.find('.', at), host.size());
            std::string_view const part = host.substr(at, dot - at);
            if (part.empty() || part.size() > 3)
                return std::nullopt;
            unsigned value = 0;
            for (char const c : part) {
                if (c < '0' || c > '9')
                    return std::nullopt;
                value = value * 10 + static_cast<unsigned>(c - '0');
            }
            if (value > 255)
                return std::nullopt;
            out.push_back(static_cast<std::uint8_t>(value));
            at = dot + 1;
        }
        if (out.size() != 4)
            return std::nullopt;
        return out;
    }
    // IPv6: groups of hexadecimal, one "::" for a run of zeros, and
    // perhaps an IPv4 address at the end.
    std::vector<std::uint16_t> head;
    std::vector<std::uint16_t> tail;
    bool gap = false;
    std::string_view rest = host;
    if (rest.starts_with("::")) {
        gap = true;
        rest.remove_prefix(2);
    }
    while (!rest.empty()) {
        std::size_t const colon = std::min(rest.find(':'), rest.size());
        std::string_view const group = rest.substr(0, colon);
        std::vector<std::uint16_t>& into = gap ? tail : head;
        if (group.find('.') != std::string_view::npos) {
            std::optional<std::vector<std::uint8_t>> const four = address_bytes(group);
            if (!four || colon != rest.size())
                return std::nullopt;
            into.push_back(static_cast<std::uint16_t>((*four)[0] << 8 | (*four)[1]));
            into.push_back(static_cast<std::uint16_t>((*four)[2] << 8 | (*four)[3]));
            break;
        }
        if (group.empty() || group.size() > 4)
            return std::nullopt;
        unsigned value = 0;
        for (char const c : group) {
            int const digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (digit < 0)
                return std::nullopt;
            value = value * 16 + static_cast<unsigned>(digit);
        }
        into.push_back(static_cast<std::uint16_t>(value));
        if (colon == rest.size())
            break;
        rest.remove_prefix(colon + 1);
        if (rest.starts_with(":")) {
            if (gap)
                return std::nullopt;
            gap = true;
            rest.remove_prefix(1);
        } else if (rest.empty()) {
            return std::nullopt;
        }
    }
    if (head.size() + tail.size() > 8 || (!gap && head.size() != 8))
        return std::nullopt;
    std::vector<std::uint16_t> groups = head;
    groups.resize(8 - tail.size(), 0);
    groups.insert(groups.end(), tail.begin(), tail.end());
    std::vector<std::uint8_t> out;
    for (std::uint16_t const group : groups) {
        out.push_back(static_cast<std::uint8_t>(group >> 8));
        out.push_back(static_cast<std::uint8_t>(group & 0xff));
    }
    return out;
}

// Whether `text` is matched by a pattern whose only special letter is '*',
// which stands for any run of letters.
bool glob_matches(std::string_view pattern, std::string_view text)
{
    std::size_t p = 0;
    std::size_t t = 0;
    std::size_t star = std::string_view::npos;
    std::size_t after = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            after = t;
        } else if (p < pattern.size() && pattern[p] == text[t]) {
            ++p;
            ++t;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            t = ++after;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*')
        ++p;
    return p == pattern.size();
}

bool is_loopback(std::string_view host)
{
    if (host == "localhost" || host.ends_with(".localhost"))
        return true;
    std::optional<std::vector<std::uint8_t>> const bytes = address_bytes(host);
    if (!bytes)
        return false;
    if (bytes->size() == 4)
        return (*bytes)[0] == 127;
    return std::all_of(bytes->begin(), bytes->end() - 1, [](std::uint8_t byte) { return byte == 0; }) && bytes->back() == 1;
}

// One rule against one address.
bool rule_matches(std::string_view rule, Url const& url, std::uint16_t port)
{
    if (rule == "<local>")
        return url.host.find('.') == std::string::npos && url.host.find(':') == std::string::npos;
    // A scheme the rule is for.
    if (std::size_t const scheme_end = rule.find("://"); scheme_end != std::string_view::npos) {
        if (lowered(rule.substr(0, scheme_end)) != url.scheme)
            return false;
        rule.remove_prefix(scheme_end + 3);
    }
    // A range of addresses: an address, a slash and how many of its bits count.
    if (std::size_t const slash = rule.find('/'); slash != std::string_view::npos) {
        std::string_view base = rule.substr(0, slash);
        if (base.starts_with("[") && base.ends_with("]"))
            base = base.substr(1, base.size() - 2);
        std::optional<std::vector<std::uint8_t>> const range = address_bytes(base);
        std::optional<std::vector<std::uint8_t>> const address = address_bytes(url.host);
        std::optional<std::uint16_t> const bits = rule.substr(slash + 1) == "0" ? std::optional<std::uint16_t>(0) : port_of(rule.substr(slash + 1));
        if (!range || !address || !bits || range->size() != address->size() || *bits > range->size() * 8)
            return false;
        for (std::size_t bit = 0; bit < *bits; ++bit) {
            std::uint8_t const mask = static_cast<std::uint8_t>(0x80u >> (bit % 8));
            if (((*range)[bit / 8] & mask) != ((*address)[bit / 8] & mask))
                return false;
        }
        return true;
    }
    // A host, written out or with stars, and perhaps a port.
    std::string host;
    std::uint16_t rule_port = 0;
    std::string pattern;
    if (rule.starts_with("[")) {
        if (!split_host_port(rule, host, rule_port))
            return false;
        pattern = host;
    } else {
        std::size_t const colon = rule.rfind(':');
        bool const one_colon = colon != std::string_view::npos && rule.find(':') == colon;
        if (one_colon) {
            std::optional<std::uint16_t> const said = port_of(rule.substr(colon + 1));
            if (!said)
                return false;
            rule_port = *said;
            rule = rule.substr(0, colon);
        }
        pattern = lowered(rule);
    }
    if (rule_port != 0 && rule_port != port)
        return false;
    if (pattern.empty())
        return rule_port != 0;
    if (pattern.starts_with("."))
        pattern.insert(pattern.begin(), '*');
    return glob_matches(pattern, url.host);
}

struct State {
    std::mutex mutex;
    ProxyConfig config;
    std::uint64_t generation = 0;
    PacEvaluator evaluator;
    ProxyAuthAsk ask;
    ProxyErrorListener listener;
    // A script fetched from where the settings say, and when it may be
    // asked for again after it could not be had.
    std::string fetched_script;
    bool script_fetched = false;
    std::int64_t script_retry_at = 0;
    // What the script answered, by the address it was shown.
    std::map<std::string, std::string> answers;
    // The proxies found down, by key, and until when each is passed over.
    std::map<std::string, std::int64_t> down_until;
    // What each was signed in to with.
    std::map<std::string, ProxyCredentials> credentials;
};

State& state()
{
    static State* const kept = new State; // (fetches on other threads may outlive main)
    return *kept;
}

std::int64_t steady_seconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

constexpr std::int64_t down_for_seconds = 300;
constexpr std::int64_t script_retry_seconds = 30;

}

std::string ProxyServer::key() const
{
    std::string_view name;
    switch (kind) {
    case Kind::Direct:
        return "direct";
    case Kind::Http:
        name = "http";
        break;
    case Kind::Https:
        name = "https";
        break;
    case Kind::Socks4:
        name = "socks4";
        break;
    case Kind::Socks5:
        name = "socks5";
        break;
    }
    std::string const shown = host.find(':') != std::string::npos ? "[" + host + "]" : host;
    return std::string(name) + "://" + shown + ":" + std::to_string(port);
}

std::optional<ProxyServer> parse_proxy_address(std::string_view text, ProxyServer::Kind unsaid)
{
    text = trimmed(text);
    ProxyServer server;
    server.kind = unsaid;
    if (std::size_t const scheme_end = text.find("://"); scheme_end != std::string_view::npos) {
        std::string const scheme = lowered(text.substr(0, scheme_end));
        if (scheme == "http")
            server.kind = ProxyServer::Kind::Http;
        else if (scheme == "https")
            server.kind = ProxyServer::Kind::Https;
        else if (scheme == "socks" || scheme == "socks5" || scheme == "socks5h")
            server.kind = ProxyServer::Kind::Socks5;
        else if (scheme == "socks4" || scheme == "socks4a")
            server.kind = ProxyServer::Kind::Socks4;
        else if (scheme == "direct")
            return ProxyServer {};
        else
            return std::nullopt;
        text.remove_prefix(scheme_end + 3);
    }
    if (server.kind == ProxyServer::Kind::Direct)
        return std::nullopt;
    // (A path after the host says nothing.)
    if (std::size_t const slash = text.find('/'); slash != std::string_view::npos)
        text = text.substr(0, slash);
    if (std::size_t const at = text.rfind('@'); at != std::string_view::npos) {
        std::string_view const who = text.substr(0, at);
        std::size_t const colon = who.find(':');
        server.username = percent_decoded(who.substr(0, colon));
        if (colon != std::string_view::npos)
            server.password = percent_decoded(who.substr(colon + 1));
        text.remove_prefix(at + 1);
    }
    if (!split_host_port(text, server.host, server.port))
        return std::nullopt;
    if (server.port == 0)
        server.port = usual_port(server.kind);
    return server;
}

std::vector<ProxyServer> parse_pac_answer(std::string_view answer)
{
    std::vector<ProxyServer> out;
    while (!answer.empty()) {
        std::size_t const end = std::min(answer.find(';'), answer.size());
        std::string_view const entry = trimmed(answer.substr(0, end));
        answer.remove_prefix(std::min(end + 1, answer.size()));
        if (entry.empty())
            continue;
        std::size_t const space = entry.find_first_of(" \t");
        std::string const word = lowered(entry.substr(0, space));
        std::string_view const where = space == std::string_view::npos ? std::string_view() : trimmed(entry.substr(space));
        if (word == "direct" && where.empty()) {
            out.push_back(ProxyServer {});
            continue;
        }
        ProxyServer server;
        if (word == "proxy" || word == "http")
            server.kind = ProxyServer::Kind::Http;
        else if (word == "https")
            server.kind = ProxyServer::Kind::Https;
        else if (word == "socks" || word == "socks4")
            server.kind = ProxyServer::Kind::Socks4;
        else if (word == "socks5")
            server.kind = ProxyServer::Kind::Socks5;
        else
            continue;
        if (!split_host_port(where, server.host, server.port))
            continue;
        if (server.port == 0)
            server.port = usual_port(server.kind);
        if (std::find(out.begin(), out.end(), server) == out.end())
            out.push_back(std::move(server));
    }
    if (out.empty())
        out.push_back(ProxyServer {});
    return out;
}

bool proxy_bypassed(Url const& url, std::vector<std::string> const& rules)
{
    std::uint16_t const port = url.port.value_or(url.scheme == "https" || url.scheme == "wss" ? 443 : 80);
    bool loopback_too = false;
    for (std::string const& written : rules) {
        std::string_view const rule = trimmed(written);
        if (rule == "<-loopback>")
            loopback_too = true;
        else if (!rule.empty() && rule_matches(rule, url, port))
            return true;
    }
    return !loopback_too && is_loopback(url.host);
}

ProxyConfig proxy_config_from_environment(std::function<std::optional<std::string>(std::string_view)> const& variable)
{
    auto const read = [&variable](std::string_view lower, std::string_view upper) -> std::optional<std::string> {
        for (std::string_view const name : { lower, upper }) {
            if (std::optional<std::string> value = variable(name); value && !trimmed(*value).empty())
                return value;
        }
        return std::nullopt;
    };
    ProxyConfig config;
    auto const server = [&](std::string_view lower, std::string_view upper) -> std::optional<ProxyServer> {
        std::optional<std::string> const text = read(lower, upper);
        std::optional<ProxyServer> parsed = text ? parse_proxy_address(*text) : std::nullopt;
        if (parsed && parsed->direct())
            parsed.reset();
        return parsed;
    };
    // (A program run as CGI is handed HTTP_PROXY by whoever calls it: only
    // the lower-case name is read for http, as curl does.)
    config.http = server("http_proxy", "http_proxy");
    config.https = server("https_proxy", "HTTPS_PROXY");
    config.fallback = server("all_proxy", "ALL_PROXY");
    if (!config.http && !config.https && !config.fallback)
        return config;
    config.mode = ProxyConfig::Mode::Manual;
    if (std::optional<std::string> const none = read("no_proxy", "NO_PROXY")) {
        std::string_view rest = *none;
        while (!rest.empty()) {
            std::size_t const end = std::min(rest.find_first_of(", "), rest.size());
            std::string_view const entry = trimmed(rest.substr(0, end));
            rest.remove_prefix(std::min(end + 1, rest.size()));
            if (entry.empty())
                continue;
            if (entry == "*") {
                // Everything goes direct.
                return ProxyConfig {};
            }
            config.bypass.emplace_back(entry);
            // A name there stands for the hosts beneath it as well.
            bool const plain_name = entry.find_first_of("*/[") == std::string_view::npos && !entry.starts_with(".") && !address_bytes(entry)
                && entry.find(':') == std::string_view::npos;
            if (plain_name)
                config.bypass.push_back("*." + std::string(entry));
        }
    }
    return config;
}

void set_proxy_config(ProxyConfig config)
{
    State& kept = state();
    std::lock_guard<std::mutex> const lock(kept.mutex);
    if (kept.config == config)
        return;
    kept.config = std::move(config);
    ++kept.generation;
    kept.fetched_script.clear();
    kept.script_fetched = false;
    kept.script_retry_at = 0;
    kept.answers.clear();
    kept.down_until.clear();
}

ProxyConfig proxy_config()
{
    State& kept = state();
    std::lock_guard<std::mutex> const lock(kept.mutex);
    return kept.config;
}

void set_pac_evaluator(PacEvaluator evaluator)
{
    State& kept = state();
    std::lock_guard<std::mutex> const lock(kept.mutex);
    kept.evaluator = std::move(evaluator);
    kept.answers.clear();
}

namespace {

// The script in force: the settings' own text, or the file at the address
// they give, fetched once (direct, never through a proxy) and again after a
// while when it could not be had. Nothing while there is none.
std::optional<std::string> script_in_force(std::uint64_t& generation)
{
    State& kept = state();
    std::string address;
    {
        std::lock_guard<std::mutex> const lock(kept.mutex);
        generation = kept.generation;
        if (!kept.config.script.empty())
            return kept.config.script;
        if (kept.script_fetched)
            return kept.fetched_script;
        if (kept.config.script_url.empty() || steady_seconds() < kept.script_retry_at)
            return std::nullopt;
        address = kept.config.script_url;
        // (Whoever comes meanwhile goes direct rather than fetch it too.)
        kept.script_retry_at = steady_seconds() + script_retry_seconds;
    }
    std::optional<std::string> text;
    if (std::optional<Url> const url = parse_url(address); url && (url->scheme == "http" || url->scheme == "https")) {
        FetchOptions options;
        options.direct = true;
        options.max_body = 1024u * 1024u;
        options.receive_timeout_ms = 15000;
        FetchResult const fetched = fetch(*url, options);
        if (fetched.response && fetched.response->status == 200)
            text = std::string(fetched.response->body.begin(), fetched.response->body.end());
    } else if (url && url->scheme == "data") {
        // "data:<type>[;base64],<text>"
        std::size_t const comma = address.find(',');
        if (comma != std::string::npos) {
            std::string_view const head = std::string_view(address).substr(0, comma);
            std::string_view const body = std::string_view(address).substr(comma + 1);
            if (head.ends_with(";base64")) {
                if (std::optional<std::vector<std::uint8_t>> const bytes = base64_decode(body))
                    text = std::string(bytes->begin(), bytes->end());
            } else {
                text = percent_decoded(body);
            }
        }
    }
    std::lock_guard<std::mutex> const lock(kept.mutex);
    if (kept.generation != generation)
        return std::nullopt; // the settings changed while it came
    if (!text) {
        if (kept.listener) {
            ProxyErrorListener const listener = kept.listener;
            listener(ProxyServer {}, "the proxy script at " + address + " could not be fetched");
        }
        return std::nullopt;
    }
    kept.fetched_script = *text;
    kept.script_fetched = true;
    return text;
}

std::vector<ProxyServer> by_script(Url const& url)
{
    State& kept = state();
    std::uint64_t generation = 0;
    std::optional<std::string> const script = script_in_force(generation);
    if (!script)
        return { ProxyServer {} };
    // A script is shown the whole of an http address, and of an https one
    // only where it leads: what follows the host is the page's own business.
    std::string shown;
    if (url.scheme == "https" || url.scheme == "wss") {
        shown = url.scheme + "://" + url.serialize_host() + (url.port ? ":" + std::to_string(*url.port) : std::string()) + "/";
    } else {
        Url bare = url;
        bare.username.clear();
        bare.password.clear();
        shown = bare.serialize(true);
    }
    PacEvaluator evaluator;
    {
        std::lock_guard<std::mutex> const lock(kept.mutex);
        if (auto const found = kept.answers.find(shown); found != kept.answers.end() && kept.generation == generation)
            return parse_pac_answer(found->second);
        evaluator = kept.evaluator;
    }
    std::optional<std::string> const answer = evaluator ? evaluator(*script, shown, url.host) : std::nullopt;
    if (!answer) {
        report_proxy_error(ProxyServer {}, "the proxy script gave no answer for " + shown);
        return { ProxyServer {} };
    }
    {
        std::lock_guard<std::mutex> const lock(kept.mutex);
        if (kept.generation == generation) {
            if (kept.answers.size() >= 2048)
                kept.answers.clear();
            kept.answers[shown] = *answer;
        }
    }
    return parse_pac_answer(*answer);
}

}

std::vector<ProxyServer> proxies_for(Url const& url)
{
    State& kept = state();
    ProxyConfig config;
    {
        std::lock_guard<std::mutex> const lock(kept.mutex);
        if (kept.config.mode == ProxyConfig::Mode::Direct)
            return { ProxyServer {} };
        config = kept.config;
    }
    if (url.host.empty() || proxy_bypassed(url, config.bypass))
        return { ProxyServer {} };
    std::vector<ProxyServer> route;
    if (config.mode == ProxyConfig::Mode::Script) {
        route = by_script(url);
    } else {
        bool const secure = url.scheme == "https" || url.scheme == "wss";
        std::optional<ProxyServer> const& own = secure ? config.https : config.http;
        if (own)
            route.push_back(*own);
        else if (config.fallback)
            route.push_back(*config.fallback);
        else
            route.push_back(ProxyServer {});
    }
    // The ones lately found down go last, in the order they were in.
    if (route.size() > 1) {
        std::int64_t const now = steady_seconds();
        std::lock_guard<std::mutex> const lock(kept.mutex);
        std::stable_partition(route.begin(), route.end(), [&](ProxyServer const& one) {
            auto const found = kept.down_until.find(one.key());
            return found == kept.down_until.end() || found->second <= now;
        });
    }
    return route;
}

std::vector<ProxyServer> proxies_for(bool secure, std::string const& host, std::uint16_t port)
{
    {
        State& kept = state();
        std::lock_guard<std::mutex> const lock(kept.mutex);
        if (kept.config.mode == ProxyConfig::Mode::Direct)
            return { ProxyServer {} };
    }
    std::string const shown = host.find(':') != std::string::npos ? "[" + host + "]" : host;
    std::optional<Url> const url = parse_url(std::string(secure ? "https://" : "http://") + shown + ":" + std::to_string(port) + "/");
    if (!url)
        return { ProxyServer {} };
    return proxies_for(*url);
}

void note_proxy_failed(ProxyServer const& proxy)
{
    if (proxy.direct())
        return;
    State& kept = state();
    std::lock_guard<std::mutex> const lock(kept.mutex);
    kept.down_until[proxy.key()] = steady_seconds() + down_for_seconds;
}

void note_proxy_worked(ProxyServer const& proxy)
{
    if (proxy.direct())
        return;
    State& kept = state();
    std::lock_guard<std::mutex> const lock(kept.mutex);
    kept.down_until.erase(proxy.key());
}

void set_proxy_auth_ask(ProxyAuthAsk ask)
{
    State& kept = state();
    std::lock_guard<std::mutex> const lock(kept.mutex);
    kept.ask = std::move(ask);
}

std::optional<ProxyCredentials> proxy_credentials(ProxyServer const& proxy, ProxyChallenge const* challenge)
{
    State& kept = state();
    ProxyAuthAsk ask;
    {
        std::lock_guard<std::mutex> const lock(kept.mutex);
        if (!challenge || !challenge->failed_before) {
            if (!proxy.username.empty() || !proxy.password.empty())
                return ProxyCredentials { proxy.username, proxy.password };
            if (auto const found = kept.credentials.find(proxy.key()); found != kept.credentials.end())
                return found->second;
        }
        if (!challenge)
            return std::nullopt;
        if (challenge->failed_before)
            kept.credentials.erase(proxy.key());
        ask = kept.ask;
    }
    std::optional<ProxyCredentials> answered = ask ? ask(*challenge) : std::nullopt;
    if (answered) {
        std::lock_guard<std::mutex> const lock(kept.mutex);
        kept.credentials[proxy.key()] = *answered;
    }
    return answered;
}

void set_proxy_error_listener(ProxyErrorListener listener)
{
    State& kept = state();
    std::lock_guard<std::mutex> const lock(kept.mutex);
    kept.listener = std::move(listener);
}

void report_proxy_error(ProxyServer const& proxy, std::string const& error)
{
    State& kept = state();
    ProxyErrorListener listener;
    {
        std::lock_guard<std::mutex> const lock(kept.mutex);
        listener = kept.listener;
    }
    if (listener)
        listener(proxy, error);
}

AuthChallengeWords parse_auth_challenge(std::string_view field)
{
    field = trimmed(field);
    AuthChallengeWords words;
    std::size_t const space = field.find_first_of(" \t");
    words.scheme = lowered(field.substr(0, space));
    if (space == std::string_view::npos)
        return words;
    std::string const rest = lowered(field.substr(space));
    std::size_t const at = rest.find("realm=");
    if (at == std::string::npos)
        return words;
    std::string_view value = field.substr(space + at + 6);
    if (value.starts_with("\"")) {
        value.remove_prefix(1);
        for (std::size_t i = 0; i < value.size() && value[i] != '"'; ++i) {
            if (value[i] == '\\' && i + 1 < value.size())
                ++i;
            words.realm.push_back(value[i]);
        }
    } else {
        words.realm = std::string(value.substr(0, value.find_first_of(", \t")));
    }
    return words;
}

std::string basic_authorization(ProxyCredentials const& credentials)
{
    std::string const pair = credentials.username + ":" + credentials.password;
    return "Basic " + base64_encode(std::span<std::uint8_t const>(reinterpret_cast<std::uint8_t const*>(pair.data()), pair.size()));
}

}
