#include "ui/ProxyScript.h"

#include "js/Interpreter.h"
#include "net/Proxy.h"
#include "platform/HostCache.h"
#include "platform/Net.h"

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <span>
#include <thread>

namespace sashfold::ui {

namespace {

// The helpers a proxy script is written against, as the format's first
// description gives them (Netscape's "Navigator Proxy Auto-Config File
// Format"). dnsResolve and myIpAddress are the host's; the rest are here.
constexpr char const* helpers = R"js(
function isPlainHostName(host) { return String(host).indexOf(".") < 0; }
function dnsDomainIs(host, domain) {
    host = String(host); domain = String(domain);
    return host.length >= domain.length && host.substring(host.length - domain.length) === domain;
}
function localHostOrDomainIs(host, hostdom) {
    host = String(host); hostdom = String(hostdom);
    return host === hostdom || hostdom.lastIndexOf(host + ".", 0) === 0;
}
function isResolvable(host) { return dnsResolve(host) !== null; }
function convert_addr(text) {
    var parts = String(text).split(".");
    return (((parts[0] & 0xff) << 24) | ((parts[1] & 0xff) << 16) | ((parts[2] & 0xff) << 8) | (parts[3] & 0xff)) >>> 0;
}
function isInNet(host, pattern, mask) {
    var address = /^\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}$/.test(host) ? host : dnsResolve(host);
    if (address === null)
        return false;
    var bits = convert_addr(mask);
    return ((convert_addr(address) & bits) >>> 0) === ((convert_addr(pattern) & bits) >>> 0);
}
function dnsDomainLevels(host) { return String(host).split(".").length - 1; }
function shExpMatch(text, pattern) {
    var source = String(pattern).replace(/[.+^${}()|[\]\\]/g, "\\$&").replace(/\*/g, ".*").replace(/\?/g, ".");
    return new RegExp("^" + source + "$").test(String(text));
}
function weekdayRange() {
    var days = ["SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"];
    var count = arguments.length;
    var gmt = count > 1 && arguments[count - 1] === "GMT";
    if (gmt)
        --count;
    var now = new Date();
    var today = gmt ? now.getUTCDay() : now.getDay();
    var first = days.indexOf(arguments[0]);
    var last = count > 1 ? days.indexOf(arguments[1]) : first;
    if (first < 0 || last < 0)
        return false;
    return first <= last ? today >= first && today <= last : today >= first || today <= last;
}
function dateRange() {
    var months = ["JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"];
    var given = [];
    var gmt = false;
    for (var i = 0; i < arguments.length; ++i) {
        if (arguments[i] === "GMT")
            gmt = true;
        else
            given.push(arguments[i]);
    }
    var now = new Date();
    var today = gmt ? { d: now.getUTCDate(), m: now.getUTCMonth(), y: now.getUTCFullYear() }
                    : { d: now.getDate(), m: now.getMonth(), y: now.getFullYear() };
    // Each end of the range, as far as it was said: a day, a month, a year.
    var half = given.length > 1 && given.length % 2 === 0 ? given.length / 2 : given.length;
    var end = function (from) {
        var at = {};
        for (var i = from; i < from + half && i < given.length; ++i) {
            var one = given[i];
            if (typeof one === "string")
                at.m = months.indexOf(one);
            else if (one > 31)
                at.y = one;
            else
                at.d = one;
        }
        return at;
    };
    var first = end(0);
    var last = given.length > half ? end(half) : first;
    var order = function (at) {
        return (at.y !== undefined ? at.y : today.y) * 10000 + (at.m !== undefined ? at.m : today.m) * 100 + (at.d !== undefined ? at.d : today.d);
    };
    var low = order(first);
    var high = order(last);
    var here = today.y * 10000 + today.m * 100 + today.d;
    if (low <= high)
        return here >= low && here <= high;
    return here >= low || here <= high;
}
function timeRange() {
    var count = arguments.length;
    var gmt = count > 1 && arguments[count - 1] === "GMT";
    if (gmt)
        --count;
    var now = new Date();
    var seconds = gmt ? now.getUTCHours() * 3600 + now.getUTCMinutes() * 60 + now.getUTCSeconds()
                      : now.getHours() * 3600 + now.getMinutes() * 60 + now.getSeconds();
    var low;
    var high;
    if (count === 1) {
        low = arguments[0] * 3600;
        high = low + 3599;
    } else if (count === 2) {
        low = arguments[0] * 3600;
        high = arguments[1] * 3600 + 3599; // through the end of the hour named last
    } else if (count === 4) {
        low = arguments[0] * 3600 + arguments[1] * 60;
        high = arguments[2] * 3600 + arguments[3] * 60 + 59; // and of the minute
    } else if (count === 6) {
        low = arguments[0] * 3600 + arguments[1] * 60 + arguments[2];
        high = arguments[3] * 3600 + arguments[4] * 60 + arguments[5];
    } else {
        return false;
    }
    return low <= high ? seconds >= low && seconds <= high : seconds >= low || seconds <= high;
}
function alert() {}
)js";

// (Not called "quoted": with a std::string to quote, a call by that name
// finds the standard library's own std::quoted wherever its header has
// been read, and that one is the better match.)
std::string script_literal(std::string_view text)
{
    static constexpr char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (char const c : text) {
        auto const byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (byte < 0x20 || byte == 0x7f) {
            out += "\\u00";
            out.push_back(hex[byte >> 4]);
            out.push_back(hex[byte & 0xf]);
        } else {
            out.push_back(c);
        }
    }
    return out + "\"";
}

// The first IPv4 address of a name, written out; an address is itself.
std::optional<std::string> first_address(std::string const& host)
{
    if (!host.empty() && host.find_first_not_of("0123456789.") == std::string::npos)
        return host;
    if (host.empty() || !platform::TcpSocket::look_up(host))
        return std::nullopt;
    std::optional<std::vector<platform::ResolvedAddress>> const found
        = platform::host_cache().find(host, platform::HostCache::Clock::now());
    if (!found)
        return std::nullopt;
    for (platform::ResolvedAddress const& one : *found) {
        // (An IPv4 socket address: its family, its port, then its four bytes.)
        if (one.address.size() == 16) {
            return std::to_string(one.address[4]) + "." + std::to_string(one.address[5]) + "." + std::to_string(one.address[6]) + "."
                + std::to_string(one.address[7]);
        }
    }
    return std::nullopt;
}

// One script on an engine of its own. Made, asked and destroyed on the
// runner's thread alone.
class Loaded {
public:
    explicit Loaded(std::string const& script)
    {
        m_engine.global()->put(m_engine.key("dnsResolve"),
            js::Value::object(m_engine.new_native("dnsResolve", 1,
                [](js::Interpreter& engine, js::Value const&, std::span<js::Value const> arguments) -> std::optional<js::Value> {
                    if (arguments.empty())
                        return js::Value::null();
                    std::optional<js::JsString*> const name = engine.to_string(arguments[0]);
                    if (!name)
                        return std::nullopt;
                    std::optional<std::string> const address = first_address((*name)->to_utf8());
                    return address ? js::Value::string(engine.string(*address)) : js::Value::null();
                })));
        m_engine.global()->put(m_engine.key("myIpAddress"),
            js::Value::object(m_engine.new_native("myIpAddress", 0,
                [](js::Interpreter& engine, js::Value const&, std::span<js::Value const>) -> std::optional<js::Value> {
                    return js::Value::string(engine.string("127.0.0.1"));
                })));
        m_engine.set_interrupt([this] { return std::chrono::steady_clock::now() > m_deadline; });
        allow(std::chrono::seconds(5));
        m_ok = m_engine.run_script(helpers, "<proxy script helpers>", true).ok && m_engine.run_script(script, "<proxy script>").ok;
    }

    std::optional<std::string> ask(std::string const& url, std::string const& host)
    {
        if (!m_ok)
            return std::nullopt;
        allow(std::chrono::seconds(5));
        js::Outcome const outcome = m_engine.run_script("FindProxyForURL(" + script_literal(url) + ", " + script_literal(host) + ")", "<proxy script call>");
        if (!outcome.ok || outcome.value.is_undefined() || outcome.value.is_null())
            return std::nullopt;
        std::optional<js::JsString*> const text = m_engine.to_string(outcome.value);
        return text ? std::optional<std::string>((*text)->to_utf8()) : std::nullopt;
    }

private:
    void allow(std::chrono::seconds time) { m_deadline = std::chrono::steady_clock::now() + time; }

    js::Interpreter m_engine;
    std::chrono::steady_clock::time_point m_deadline;
    bool m_ok = false;
};

// The thread the scripts run on, and the one question it is answering.
class Runner {
public:
    std::optional<std::string> ask(std::string const& script, std::string const& url, std::string const& host)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        // One question at a time.
        m_free.wait(lock, [this] { return !m_asked && !m_answered; });
        if (!m_thread.joinable())
            m_thread = std::thread([this] { run(); });
        m_script = &script;
        m_url = &url;
        m_host = &host;
        m_asked = true;
        m_work.notify_one();
        m_done.wait(lock, [this] { return m_answered; });
        std::optional<std::string> answer = std::move(m_answer);
        m_answered = false;
        m_free.notify_one();
        return answer;
    }

private:
    void run()
    {
        std::unique_ptr<Loaded> loaded;
        std::string loaded_script;
        std::unique_lock<std::mutex> lock(m_mutex);
        while (true) {
            m_work.wait(lock, [this] { return m_asked; });
            std::string const script = *m_script;
            std::string const url = *m_url;
            std::string const host = *m_host;
            lock.unlock();
            if (!loaded || loaded_script != script) {
                loaded.reset();
                loaded = std::make_unique<Loaded>(script);
                loaded_script = script;
            }
            std::optional<std::string> answer = loaded->ask(url, host);
            lock.lock();
            m_answer = std::move(answer);
            m_asked = false;
            m_answered = true;
            m_done.notify_all();
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_free;
    std::condition_variable m_work;
    std::condition_variable m_done;
    std::thread m_thread;
    std::string const* m_script = nullptr;
    std::string const* m_url = nullptr;
    std::string const* m_host = nullptr;
    std::optional<std::string> m_answer;
    bool m_asked = false;
    bool m_answered = false;
};

Runner& runner()
{
    static Runner* const kept = new Runner; // (its thread runs for as long as the process does)
    return *kept;
}

}

std::optional<std::string> evaluate_proxy_script(std::string const& script, std::string const& url, std::string const& host)
{
    return runner().ask(script, url, host);
}

void install_proxy_script_evaluator()
{
    net::set_pac_evaluator(evaluate_proxy_script);
}

}
