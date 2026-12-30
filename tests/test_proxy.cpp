#include "Test.h"

#include "net/Connections.h"
#include "net/Http.h"
#include "net/Proxy.h"
#include "platform/Net.h"
#include "ui/Browser.h"
#include "ui/ProxyScript.h"
#include "ui/ShellLoader.h"
#include "ui/Theme.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// Proxies: how a proxy's address and a script's answer are read, which
// addresses go direct, and fetches made through proxies of each kind that
// run here on loopback and say what they were asked. The hosts fetched from
// are names that never resolve: a response can only have come through the
// proxy.

using namespace sashfold;

namespace {

using Kind = net::ProxyServer::Kind;

net::Url url_of(std::string_view text)
{
    return *net::parse_url(text);
}

std::string text_of(std::vector<std::uint8_t> const& bytes)
{
    return std::string(bytes.begin(), bytes.end());
}

bool send_text(platform::TcpSocket& socket, std::string_view text)
{
    return socket.send_all(reinterpret_cast<std::uint8_t const*>(text.data()), text.size());
}

// Reads up to the blank line that ends a request's head; the head without it.
std::string read_head(platform::TcpSocket& socket)
{
    std::string head;
    while (!head.ends_with("\r\n\r\n")) {
        std::uint8_t byte = 0;
        if (socket.receive(&byte, 1) <= 0)
            return head;
        head.push_back(static_cast<char>(byte));
    }
    return head.substr(0, head.size() - 4);
}

std::vector<std::uint8_t> read_bytes(platform::TcpSocket& socket, std::size_t count)
{
    std::vector<std::uint8_t> out(count);
    std::size_t got = 0;
    while (got < count) {
        std::ptrdiff_t const more = socket.receive(out.data() + got, count - got);
        if (more <= 0)
            break;
        got += static_cast<std::size_t>(more);
    }
    out.resize(got);
    return out;
}

void answer(platform::TcpSocket& socket, std::string_view body, std::string_view more_fields = {})
{
    send_text(socket, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n"
            + std::string(more_fields) + "\r\n" + std::string(body));
}

// A server on loopback that hands each connection to `serve`, on a thread
// of its own, until it is destroyed.
class Server {
public:
    explicit Server(std::function<void(platform::TcpSocket&)> serve)
        : m_listener(platform::TcpListener::listen_loopback())
        , m_serve(std::move(serve))
    {
        if (m_listener) {
            m_thread = std::thread([this] {
                while (true) {
                    std::optional<platform::TcpSocket> client = m_listener->accept();
                    if (!client || m_stop)
                        break;
                    ++m_connections;
                    m_serve(*client);
                }
            });
        }
    }
    ~Server()
    {
        // (A thread waiting in accept is woken by a connection, not by the
        // listener closing.)
        m_stop = true;
        if (m_listener) {
            if (auto poke = platform::TcpSocket::connect("127.0.0.1", m_listener->port()))
                poke->close();
        }
        if (m_thread.joinable())
            m_thread.join();
    }
    std::uint16_t port() const { return m_listener ? m_listener->port() : std::uint16_t { 0 }; }
    int connections() const { return m_connections; }
    net::ProxyServer as(Kind kind) const
    {
        net::ProxyServer proxy;
        proxy.kind = kind;
        proxy.host = "127.0.0.1";
        proxy.port = port();
        return proxy;
    }

private:
    std::optional<platform::TcpListener> m_listener;
    std::function<void(platform::TcpSocket&)> m_serve;
    std::thread m_thread;
    std::atomic<int> m_connections = 0;
    std::atomic<bool> m_stop = false;
};

// What the proxies here were asked, for the checks to read.
struct Seen {
    std::mutex mutex;
    std::vector<std::string> lines;
    void add(std::string line)
    {
        std::lock_guard<std::mutex> const lock(mutex);
        lines.push_back(std::move(line));
    }
    std::string all()
    {
        std::lock_guard<std::mutex> const lock(mutex);
        std::string out;
        for (std::string const& line : lines)
            out += (out.empty() ? "" : " | ") + line;
        lines.clear();
        return out;
    }
};

std::string first_line(std::string const& head)
{
    return head.substr(0, head.find("\r\n"));
}

std::string field_of(std::string const& head, std::string_view name)
{
    std::string const wanted = "\r\n" + std::string(name) + ": ";
    std::size_t const at = head.find(wanted);
    if (at == std::string::npos)
        return {};
    std::size_t const from = at + wanted.size();
    return head.substr(from, head.find("\r\n", from) - from);
}

net::ProxyConfig manual(std::optional<net::ProxyServer> http, std::optional<net::ProxyServer> https = std::nullopt,
    std::optional<net::ProxyServer> fallback = std::nullopt)
{
    net::ProxyConfig config;
    config.mode = net::ProxyConfig::Mode::Manual;
    config.http = std::move(http);
    config.https = std::move(https);
    config.fallback = std::move(fallback);
    return config;
}

std::string fetched(std::string_view address)
{
    net::FetchResult const result = net::fetch(url_of(address));
    if (!result.response)
        return "error: " + result.error;
    return std::to_string(result.response->status) + " " + text_of(result.response->body);
}

void test_addresses()
{
    std::optional<net::ProxyServer> plain = net::parse_proxy_address("proxy.test:3128");
    CHECK(plain && plain->kind == Kind::Http && plain->host == "proxy.test" && plain->port == 3128);
    CHECK_EQ(plain->key(), std::string("http://proxy.test:3128"));
    std::optional<net::ProxyServer> const secure = net::parse_proxy_address(" HTTPS://Proxy.Test ");
    CHECK(secure && secure->kind == Kind::Https && secure->host == "proxy.test" && secure->port == 443);
    std::optional<net::ProxyServer> const socks = net::parse_proxy_address("socks5://me:p%40ss@[::1]:9050/");
    CHECK(socks && socks->kind == Kind::Socks5 && socks->host == "::1" && socks->port == 9050);
    CHECK(socks && socks->username == "me" && socks->password == "p@ss");
    CHECK_EQ(socks->key(), std::string("socks5://[::1]:9050")); // never the credentials
    std::optional<net::ProxyServer> const four = net::parse_proxy_address("socks4a://old.test");
    CHECK(four && four->kind == Kind::Socks4 && four->port == 1080);
    CHECK(net::parse_proxy_address("socks://s.test", Kind::Http)->kind == Kind::Socks5);
    CHECK(net::parse_proxy_address("only.test", Kind::Socks5)->kind == Kind::Socks5);
    CHECK(!net::parse_proxy_address("ftp://proxy.test"));
    CHECK(!net::parse_proxy_address("proxy.test:0"));
    CHECK(!net::parse_proxy_address("proxy.test:70000"));
    CHECK(!net::parse_proxy_address(""));
    CHECK(!net::parse_proxy_address("http://"));

    // A script's answer, in order; what says nothing known is left out.
    std::vector<net::ProxyServer> const route
        = net::parse_pac_answer(" PROXY a.test:8080; HTTPS b.test ;SOCKS5 c.test:1; SOCKS d.test; bogus e.test:1; PROXY a.test:8080; DIRECT");
    CHECK_EQ(route.size(), std::size_t { 5 });
    CHECK_EQ(route[0].key(), std::string("http://a.test:8080"));
    CHECK_EQ(route[1].key(), std::string("https://b.test:443"));
    CHECK_EQ(route[2].key(), std::string("socks5://c.test:1"));
    CHECK_EQ(route[3].key(), std::string("socks4://d.test:1080"));
    CHECK(route[4].direct());
    CHECK(net::parse_pac_answer("").size() == 1 && net::parse_pac_answer("").front().direct());
    CHECK(net::parse_pac_answer("nonsense").front().direct());
    CHECK(net::parse_pac_answer("direct").front().direct());

    net::AuthChallengeWords const words = net::parse_auth_challenge(" Basic realm=\"The \\\"inner\\\" net\", charset=\"UTF-8\"");
    CHECK_EQ(words.scheme, std::string("basic"));
    CHECK_EQ(words.realm, std::string("The \"inner\" net"));
    CHECK_EQ(net::parse_auth_challenge("Negotiate").scheme, std::string("negotiate"));
    CHECK_EQ(net::basic_authorization({ "Aladdin", "open sesame" }), std::string("Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ=="));
}

void test_bypass()
{
    auto const direct = [](std::string_view address, std::vector<std::string> const& rules) {
        return net::proxy_bypassed(url_of(address), rules);
    };
    CHECK(direct("http://example.test/", { "example.test" }));
    CHECK(!direct("http://www.example.test/", { "example.test" }));
    CHECK(direct("http://www.example.test/", { "*.example.test" }));
    CHECK(direct("http://www.example.test/", { ".example.test" }));
    CHECK(!direct("http://example.test/", { ".example.test" }));
    CHECK(direct("http://a.test:8080/", { "*:8080" }));
    CHECK(!direct("http://a.test/", { "*:8080" }));
    CHECK(direct("https://a.test/", { "a.test:443" }));
    CHECK(direct("https://a.test/", { "https://a.test" }));
    CHECK(!direct("http://a.test/", { "https://a.test" }));
    CHECK(direct("http://intranet/", { "<local>" }));
    CHECK(!direct("http://intranet.test/", { "<local>" }));
    CHECK(direct("http://192.168.7.9/", { "192.168.0.0/16" }));
    CHECK(!direct("http://192.169.7.9/", { "192.168.0.0/16" }));
    CHECK(direct("http://10.1.2.3/", { " 10.1.2.3 " }));
    CHECK(direct("http://[fe80::1]/", { "[fe80::]/10" }));
    CHECK(!direct("http://[fec0::1]/", { "[fe80::]/10" }));
    CHECK(!direct("http://name.test/", { "10.0.0.0/8" }));
    // This machine goes direct unless a rule says otherwise.
    CHECK(direct("http://localhost:8000/", {}));
    CHECK(direct("http://app.localhost/", {}));
    CHECK(direct("http://127.0.0.1/", {}));
    CHECK(direct("http://127.8.9.1/", {}));
    CHECK(direct("http://[::1]/", {}));
    CHECK(!direct("http://localhost/", { "<-loopback>" }));
    CHECK(!direct("http://128.0.0.1/", {}));

    // The environment's settings, as programs here read them.
    std::map<std::string, std::string> variables {
        { "http_proxy", "http://web.test:3128" }, { "HTTPS_PROXY", "secure.test:8443" }, { "ALL_PROXY", "socks5://socks.test" },
        { "no_proxy", "localhost, inside.test,.lab.test,10.0.0.0/8" }, { "HTTP_PROXY", "http://never.test" }
    };
    auto const variable = [&variables](std::string_view name) -> std::optional<std::string> {
        auto const found = variables.find(std::string(name));
        return found == variables.end() ? std::nullopt : std::optional<std::string>(found->second);
    };
    net::ProxyConfig const config = net::proxy_config_from_environment(variable);
    CHECK(config.mode == net::ProxyConfig::Mode::Manual);
    CHECK(config.http && config.http->key() == "http://web.test:3128");
    CHECK(config.https && config.https->key() == "http://secure.test:8443");
    CHECK(config.fallback && config.fallback->key() == "socks5://socks.test:1080");
    CHECK(net::proxy_bypassed(url_of("http://inside.test/"), config.bypass));
    CHECK(net::proxy_bypassed(url_of("http://deep.inside.test/"), config.bypass)); // a name stands for what is under it
    CHECK(net::proxy_bypassed(url_of("http://x.lab.test/"), config.bypass));
    CHECK(net::proxy_bypassed(url_of("http://10.2.3.4/"), config.bypass));
    CHECK(!net::proxy_bypassed(url_of("http://outside.test/"), config.bypass));
    variables.clear();
    CHECK(net::proxy_config_from_environment(variable).mode == net::ProxyConfig::Mode::Direct);
    variables = { { "https_proxy", "http://p.test" }, { "no_proxy", "*" } };
    CHECK(net::proxy_config_from_environment(variable).mode == net::ProxyConfig::Mode::Direct);
    variables = { { "HTTP_PROXY", "http://cgi.test" } }; // the upper-case name is not read for http
    CHECK(net::proxy_config_from_environment(variable).mode == net::ProxyConfig::Mode::Direct);
}

void test_routes()
{
    net::ProxyServer const web = *net::parse_proxy_address("web.test:1");
    net::ProxyServer const secure = *net::parse_proxy_address("https://secure.test");
    net::ProxyServer const rest = *net::parse_proxy_address("socks5://rest.test");
    net::set_proxy_config({});
    CHECK(net::proxies_for(url_of("http://a.test/")).front().direct());
    net::ProxyConfig config = manual(web, secure, rest);
    config.bypass = { "*.inside.test" };
    net::set_proxy_config(config);
    CHECK(net::proxy_config() == config);
    CHECK_EQ(net::proxies_for(url_of("http://a.test/")).front().key(), web.key());
    CHECK_EQ(net::proxies_for(url_of("https://a.test/")).front().key(), secure.key());
    CHECK_EQ(net::proxies_for(true, "a.test", 443).front().key(), secure.key());
    CHECK_EQ(net::proxies_for(false, "a.test", 8080).front().key(), web.key());
    CHECK(net::proxies_for(url_of("http://x.inside.test/")).front().direct());
    CHECK(net::proxies_for(url_of("http://127.0.0.1:9/")).front().direct());
    net::set_proxy_config(manual(std::nullopt, std::nullopt, rest));
    CHECK_EQ(net::proxies_for(url_of("http://a.test/")).front().key(), rest.key());
    CHECK_EQ(net::proxies_for(url_of("https://a.test/")).front().key(), rest.key());
    net::set_proxy_config(manual(web));
    CHECK(net::proxies_for(url_of("https://a.test/")).front().direct()); // no proxy of its own, and none for the rest
    // A connection is pooled by the proxy it goes through.
    CHECK_EQ(net::origin_key(false, "a.test", 80, web), std::string("http://a.test:80 via http://web.test:1"));
    CHECK_EQ(net::origin_key(false, "a.test", 80, net::ProxyServer {}), std::string("http://a.test:80"));
    net::set_proxy_config({});
}

// A script chooses: what it is shown, what its helpers answer, and what
// comes of a script that is no script.
void test_script()
{
    std::string const script = R"js(
        function FindProxyForURL(url, host) {
            if (isPlainHostName(host)) return "DIRECT";
            if (dnsDomainIs(host, ".inside.test")) return "PROXY inside.test:3128";
            if (shExpMatch(host, "*.s?cks.test")) return "SOCKS5 socks.test:1080";
            if (isInNet(host, "10.0.0.0", "255.0.0.0")) return "PROXY ten.test:1";
            if (localHostOrDomainIs(host, "www.whole.test")) return "HTTPS whole.test:443";
            if (host === "shown.test") return "PROXY " + url.length + ".test:" + dnsDomainLevels(host);
            if (host === "resolve.test") return String(dnsResolve("127.0.0.1")) + " " + String(dnsResolve("no-such-host.invalid")) + " " + myIpAddress();
            if (host === "days.test") return String(weekdayRange("SUN", "SAT")) + String(timeRange(0, 23)) + String(dateRange(1, 31));
            if (host === "throws.test") throw new Error("no");
            return "PROXY rest.test:8080; DIRECT";
        }
    )js";
    auto const ask = [&script](std::string const& url) {
        std::optional<std::string> const answer = ui::evaluate_proxy_script(script, url, url_of(url).host);
        return answer ? *answer : std::string("(nothing)");
    };
    CHECK_EQ(ask("http://intranet/"), std::string("DIRECT"));
    CHECK_EQ(ask("http://a.inside.test/x"), std::string("PROXY inside.test:3128"));
    CHECK_EQ(ask("http://a.socks.test/"), std::string("SOCKS5 socks.test:1080"));
    CHECK_EQ(ask("http://a.s0cks.test/"), std::string("SOCKS5 socks.test:1080"));
    CHECK_EQ(ask("http://10.20.30.40/"), std::string("PROXY ten.test:1"));
    CHECK_EQ(ask("http://www.whole.test/"), std::string("HTTPS whole.test:443"));
    CHECK_EQ(ask("http://shown.test/path?q=1"), std::string("PROXY 26.test:1"));
    CHECK_EQ(ask("http://resolve.test/"), std::string("127.0.0.1 null 127.0.0.1"));
    CHECK_EQ(ask("http://days.test/"), std::string("truetruetrue"));
    CHECK_EQ(ask("http://throws.test/"), std::string("(nothing)"));
    CHECK_EQ(ask("http://other.test/"), std::string("PROXY rest.test:8080; DIRECT")); // and goes on answering after a throw
    CHECK(!ui::evaluate_proxy_script("this is no script", "http://a.test/", "a.test"));

    // A range of times runs through the end of the last hour, minute or second
    // it names, and over midnight. The script's clock is set by the test.
    auto const at = [](std::string const& time, std::string const& range) {
        std::string const clock = "Date = function () { var t = [" + time + "]; this.getHours = this.getUTCHours = function () { return t[0]; };"
                                  "this.getMinutes = this.getUTCMinutes = function () { return t[1]; }; this.getSeconds = this.getUTCSeconds = function () { return t[2]; }; };"
                                  "function FindProxyForURL() { return String(timeRange(" + range + ")); }";
        std::optional<std::string> const answer = ui::evaluate_proxy_script(clock, "http://a.test/", "a.test");
        return answer ? *answer : std::string("(nothing)");
    };
    CHECK_EQ(at("23, 59, 59", "0, 23"), std::string("true"));
    CHECK_EQ(at("17, 59, 59", "9, 17"), std::string("true"));
    CHECK_EQ(at("18, 0, 0", "9, 17"), std::string("false"));
    CHECK_EQ(at("8, 59, 59", "9, 17"), std::string("false"));
    CHECK_EQ(at("12, 30, 0", "12"), std::string("true"));
    CHECK_EQ(at("13, 0, 0", "12"), std::string("false"));
    CHECK_EQ(at("17, 30, 59", "8, 30, 17, 30"), std::string("true"));
    CHECK_EQ(at("17, 31, 0", "8, 30, 17, 30"), std::string("false"));
    CHECK_EQ(at("0, 0, 30", "0, 0, 0, 0, 0, 30"), std::string("true"));
    CHECK_EQ(at("0, 0, 31", "0, 0, 0, 0, 0, 30"), std::string("false"));
    CHECK_EQ(at("6, 59, 59", "22, 6, 'GMT'"), std::string("true"));
    CHECK_EQ(at("7, 0, 0", "22, 6"), std::string("false"));
    CHECK(!ui::evaluate_proxy_script("var nothing = 1;", "http://a.test/", "a.test"));
    CHECK_EQ(ask("http://other.test/"), std::string("PROXY rest.test:8080; DIRECT")); // the script before it is read again

    // By the settings: an https address is shown without its path, an
    // answer is kept, and a script that fails means a direct connection.
    ui::install_proxy_script_evaluator();
    net::ProxyConfig config;
    config.mode = net::ProxyConfig::Mode::Script;
    config.script = script;
    net::set_proxy_config(config);
    CHECK_EQ(net::proxies_for(url_of("http://a.inside.test/")).front().key(), std::string("http://inside.test:3128"));
    CHECK_EQ(net::proxies_for(url_of("http://shown.test/path?q=1")).front().key(), std::string("http://26.test:1"));
    CHECK_EQ(net::proxies_for(url_of("https://shown.test/path?q=1")).front().key(), std::string("http://19.test:1"));
    CHECK_EQ(net::proxies_for(url_of("http://other.test/")).size(), std::size_t { 2 });
    CHECK(net::proxies_for(url_of("http://throws.test/")).front().direct());
    CHECK(net::proxies_for(url_of("http://127.0.0.1/")).front().direct()); // this machine is never asked about
    // The script as a data: address.
    config.script.clear();
    config.script_url = "data:application/x-ns-proxy-autoconfig,function%20FindProxyForURL(u%2C%20h)%20%7B%20return%20%22SOCKS5%20d.test%3A9%22%3B%20%7D";
    net::set_proxy_config(config);
    CHECK_EQ(net::proxies_for(url_of("http://a.test/")).front().key(), std::string("socks5://d.test:9"));
    config.script_url = "data:text/plain;base64,ZnVuY3Rpb24gRmluZFByb3h5Rm9yVVJMKCkgeyByZXR1cm4gIlBST1hZIGIudGVzdDo4IjsgfQ==";
    net::set_proxy_config(config);
    CHECK_EQ(net::proxies_for(url_of("http://a.test/")).front().key(), std::string("http://b.test:8"));
    net::set_proxy_config({});
}

// An HTTP proxy is handed a plain request with its whole address, and is
// signed in to when it asks.
void test_forwarding()
{
    Seen seen;
    Server proxy([&seen](platform::TcpSocket& client) {
        std::string const head = read_head(client);
        seen.add(first_line(head) + " [" + field_of(head, "Host") + "] [" + field_of(head, "Proxy-Authorization") + "]");
        if (first_line(head).find("/locked") != std::string::npos && field_of(head, "Proxy-Authorization") != "Basic cmVhZGVyOnNlY3JldA==") {
            send_text(client, "HTTP/1.1 407 Proxy Authentication Required\r\nProxy-Authenticate: Basic realm=\"the proxy\"\r\n"
                              "Content-Length: 6\r\nConnection: close\r\n\r\nlocked");
            return;
        }
        answer(client, "through the proxy");
    });
    net::set_proxy_config(manual(proxy.as(Kind::Http)));
    CHECK_EQ(fetched("http://origin.test/page?x=1"), std::string("200 through the proxy"));
    CHECK_EQ(seen.all(), std::string("GET http://origin.test/page?x=1 HTTP/1.1 [origin.test] []"));
    CHECK_EQ(fetched("http://origin.test:8080/"), std::string("200 through the proxy"));
    CHECK_EQ(seen.all(), std::string("GET http://origin.test:8080/ HTTP/1.1 [origin.test:8080] []"));

    // With nobody to ask, the proxy's own answer is the response.
    net::set_proxy_auth_ask(nullptr);
    CHECK_EQ(fetched("http://origin.test/locked"), std::string("407 locked"));
    CHECK_EQ(seen.all(), std::string("GET http://origin.test/locked HTTP/1.1 [origin.test] []"));
    // Asked, answered wrong, asked again as failed, answered right.
    std::vector<std::string> asked;
    net::set_proxy_auth_ask([&asked](net::ProxyChallenge const& challenge) -> std::optional<net::ProxyCredentials> {
        asked.push_back(challenge.proxy.key().substr(0, 16) + " " + challenge.scheme + " " + challenge.realm + " " + challenge.url
            + (challenge.failed_before ? " again" : ""));
        return net::ProxyCredentials { "reader", challenge.failed_before ? "secret" : "wrong" };
    });
    CHECK_EQ(fetched("http://origin.test/locked"), std::string("200 through the proxy"));
    CHECK_EQ(asked.size(), std::size_t { 2 });
    CHECK_EQ(asked[0], std::string("http://127.0.0.1 basic the proxy http://origin.test/locked"));
    CHECK_EQ(asked[1], std::string("http://127.0.0.1 basic the proxy http://origin.test/locked again"));
    CHECK_EQ(seen.all(), std::string("GET http://origin.test/locked HTTP/1.1 [origin.test] [] | "
                                     "GET http://origin.test/locked HTTP/1.1 [origin.test] [Basic cmVhZGVyOndyb25n] | "
                                     "GET http://origin.test/locked HTTP/1.1 [origin.test] [Basic cmVhZGVyOnNlY3JldA==]"));
    // What worked is remembered: the next request is signed in from the start.
    asked.clear();
    CHECK_EQ(fetched("http://origin.test/locked/too"), std::string("200 through the proxy"));
    CHECK(asked.empty());
    CHECK_EQ(seen.all(), std::string("GET http://origin.test/locked/too HTTP/1.1 [origin.test] [Basic cmVhZGVyOnNlY3JldA==]"));
    // A fetch told to go direct does, and fails: the host is no host.
    net::FetchOptions direct;
    direct.direct = true;
    CHECK(!net::fetch(url_of("http://origin.test/"), direct).response);
    CHECK_EQ(seen.all(), std::string());
    // What the settings say to sign in with is used without asking.
    net::ProxyServer signed_in = proxy.as(Kind::Http);
    signed_in.username = "reader";
    signed_in.password = "secret";
    Server other([&seen](platform::TcpSocket& client) {
        std::string const head = read_head(client);
        seen.add(first_line(head) + " [" + field_of(head, "Proxy-Authorization") + "]");
        answer(client, "other");
    });
    signed_in.port = other.port();
    net::set_proxy_config(manual(signed_in));
    CHECK_EQ(fetched("http://origin.test/"), std::string("200 other"));
    CHECK_EQ(seen.all(), std::string("GET http://origin.test/ HTTP/1.1 [Basic cmVhZGVyOnNlY3JldA==]"));
    net::set_proxy_auth_ask(nullptr);
    net::set_proxy_config({});
}

// A tunnel on CONNECT: asked for by name, signed in to, and then the
// host's own bytes.
void test_connect()
{
    Seen seen;
    Server proxy([&seen](platform::TcpSocket& client) {
        std::string const head = read_head(client);
        seen.add(first_line(head) + " [" + field_of(head, "Host") + "] [" + field_of(head, "Proxy-Authorization") + "]");
        if (first_line(head) == "CONNECT closed.test:80 HTTP/1.1") {
            send_text(client, "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n");
            return;
        }
        if (first_line(head) == "CONNECT locked.test:80 HTTP/1.1" && field_of(head, "Proxy-Authorization").empty()) {
            send_text(client, "HTTP/1.1 407 Proxy Authentication Required\r\nProxy-Authenticate: Negotiate\r\n"
                              "Proxy-Authenticate: Basic realm=\"tunnels\"\r\nContent-Length: 0\r\n\r\n");
            return;
        }
        send_text(client, "HTTP/1.1 200 Connection established\r\n\r\n");
        // From here it is the host: one request, answered.
        std::string const inner = read_head(client);
        seen.add("inside: " + first_line(inner));
        answer(client, "in the tunnel");
    });
    auto const through = [&proxy](std::string const& host, std::string& error) {
        std::optional<net::Connection> connection = net::Connection::open_through(proxy.as(Kind::Http), host, 80, false, error, nullptr, false, true);
        std::string body;
        if (connection) {
            CHECK(!connection->forwards());
            std::string const request = "GET /ws HTTP/1.1\r\nHost: " + host + "\r\n\r\n";
            connection->send_all(reinterpret_cast<std::uint8_t const*>(request.data()), request.size());
            std::uint8_t buffer[512];
            while (true) {
                std::ptrdiff_t const got = connection->receive(buffer, sizeof buffer);
                if (got <= 0)
                    break;
                body.append(reinterpret_cast<char const*>(buffer), static_cast<std::size_t>(got));
            }
        }
        return body;
    };
    std::string error;
    CHECK(through("open.test", error).ends_with("in the tunnel"));
    CHECK_EQ(seen.all(), std::string("CONNECT open.test:80 HTTP/1.1 [open.test:80] [] | inside: GET /ws HTTP/1.1"));
    CHECK_EQ(through("closed.test", error), std::string());
    CHECK(error.starts_with("the proxy at 127.0.0.1:") && error.ends_with(" refused the connection to closed.test (403 Forbidden)"));
    seen.all();
    // Nobody to ask: it fails, and says why.
    net::set_proxy_auth_ask(nullptr);
    CHECK_EQ(through("locked.test", error), std::string());
    CHECK(error.ends_with(" needs signing in to"));
    seen.all();
    std::string asked;
    net::set_proxy_auth_ask([&asked](net::ProxyChallenge const& challenge) -> std::optional<net::ProxyCredentials> {
        asked += challenge.scheme + " " + challenge.realm + " " + challenge.url + ";";
        return net::ProxyCredentials { "tunnel", "key" };
    });
    Server second([&seen](platform::TcpSocket& client) {
        std::string const head = read_head(client);
        seen.add(first_line(head) + " [" + field_of(head, "Proxy-Authorization") + "]");
        if (field_of(head, "Proxy-Authorization").empty()) {
            send_text(client, "HTTP/1.1 407 Proxy Authentication Required\r\nProxy-Authenticate: Negotiate\r\n"
                              "Proxy-Authenticate: Basic realm=\"tunnels\"\r\nContent-Length: 0\r\n\r\n");
            return;
        }
        send_text(client, "HTTP/1.1 200 OK\r\n\r\n");
        read_head(client);
        answer(client, "signed in");
    });
    {
        std::optional<net::Connection> connection
            = net::Connection::open_through(second.as(Kind::Http), "locked.test", 80, false, error, nullptr, false, true);
        CHECK(connection.has_value());
        CHECK_EQ(asked, std::string("basic tunnels http://locked.test:80/;")); // the way of signing in that is known here
        CHECK_EQ(seen.all(), std::string("CONNECT locked.test:80 HTTP/1.1 [] | CONNECT locked.test:80 HTTP/1.1 [Basic dHVubmVsOmtleQ==]"));
    }
    net::set_proxy_auth_ask(nullptr);
}

// SOCKS 5 and 4a: the greeting, the signing in, the host by name, and
// then the host's own bytes; a whole fetch goes through.
void test_socks()
{
    Seen seen;
    Server five([&seen](platform::TcpSocket& client) {
        std::vector<std::uint8_t> const hello = read_bytes(client, 2);
        if (hello.size() != 2 || hello[0] != 5)
            return;
        std::vector<std::uint8_t> const methods = read_bytes(client, hello[1]);
        bool const offers_password = std::find(methods.begin(), methods.end(), 2) != methods.end();
        std::uint8_t const choice[2] = { 5, static_cast<std::uint8_t>(offers_password ? 2 : 0) };
        client.send_all(choice, 2);
        if (offers_password) {
            std::vector<std::uint8_t> const version = read_bytes(client, 2);
            std::string const name = text_of(read_bytes(client, version[1]));
            std::vector<std::uint8_t> const size = read_bytes(client, 1);
            std::string const password = text_of(read_bytes(client, size[0]));
            seen.add("signed in as " + name + " with " + password);
            std::uint8_t const ok[2] = { 1, static_cast<std::uint8_t>(password == "sesame" ? 0 : 1) };
            client.send_all(ok, 2);
            if (password != "sesame")
                return;
        }
        std::vector<std::uint8_t> const ask = read_bytes(client, 5);
        if (ask.size() != 5 || ask[1] != 1 || ask[3] != 3)
            return;
        std::string const host = text_of(read_bytes(client, ask[4]));
        std::vector<std::uint8_t> const port = read_bytes(client, 2);
        seen.add("to " + host + ":" + std::to_string(port[0] << 8 | port[1]));
        if (host == "unreachable.test") {
            std::uint8_t const no[10] = { 5, 4, 0, 1, 0, 0, 0, 0, 0, 0 };
            client.send_all(no, 10);
            return;
        }
        std::uint8_t const yes[10] = { 5, 0, 0, 1, 127, 0, 0, 1, 0x1f, 0x90 };
        client.send_all(yes, 10);
        std::string const head = read_head(client);
        seen.add(first_line(head) + " [" + field_of(head, "Proxy-Authorization") + "]");
        answer(client, "through socks 5");
    });
    net::set_proxy_config(manual(std::nullopt, std::nullopt, five.as(Kind::Socks5)));
    CHECK_EQ(fetched("http://origin.test/five"), std::string("200 through socks 5"));
    // (To the host itself the request names only its path.)
    CHECK_EQ(seen.all(), std::string("to origin.test:80 | GET /five HTTP/1.1 []"));
    CHECK(fetched("http://unreachable.test/").find("cannot reach the host (to unreachable.test)") != std::string::npos);
    seen.all();
    net::ProxyServer signed_in = five.as(Kind::Socks5);
    signed_in.username = "ali";
    signed_in.password = "sesame";
    net::set_proxy_config(manual(std::nullopt, std::nullopt, signed_in));
    CHECK_EQ(fetched("http://origin.test:8080/in"), std::string("200 through socks 5"));
    CHECK_EQ(seen.all(), std::string("signed in as ali with sesame | to origin.test:8080 | GET /in HTTP/1.1 []"));
    signed_in.password = "wrong";
    net::set_proxy_config(manual(std::nullopt, std::nullopt, signed_in));
    CHECK(fetched("http://origin.test/").find("refused the name and password") != std::string::npos);
    seen.all();

    Server four([&seen](platform::TcpSocket& client) {
        std::vector<std::uint8_t> const ask = read_bytes(client, 8);
        if (ask.size() != 8 || ask[0] != 4 || ask[1] != 1)
            return;
        std::string user;
        std::string host;
        for (std::string* const into : { &user, &host }) {
            // (A name follows only an address that is 0.0.0.x, x not 0.)
            if (into == &host && !(ask[4] == 0 && ask[5] == 0 && ask[6] == 0 && ask[7] != 0))
                break;
            while (true) {
                std::vector<std::uint8_t> const byte = read_bytes(client, 1);
                if (byte.empty() || byte[0] == 0)
                    break;
                into->push_back(static_cast<char>(byte[0]));
            }
        }
        seen.add("v4 to " + (host.empty() ? std::to_string(ask[4]) + "." + std::to_string(ask[5]) + "." + std::to_string(ask[6]) + "." + std::to_string(ask[7]) : host)
            + ":" + std::to_string(ask[2] << 8 | ask[3]) + " as [" + user + "]");
        std::uint8_t const yes[8] = { 0, 0x5a, 0, 0, 0, 0, 0, 0 };
        client.send_all(yes, 8);
        std::string const head = read_head(client);
        seen.add(first_line(head));
        answer(client, "through socks 4");
    });
    net::ProxyServer old = four.as(Kind::Socks4);
    old.username = "me";
    net::set_proxy_config(manual(std::nullopt, std::nullopt, old));
    CHECK_EQ(fetched("http://origin.test/four"), std::string("200 through socks 4"));
    CHECK_EQ(seen.all(), std::string("v4 to origin.test:80 as [me] | GET /four HTTP/1.1"));
    CHECK_EQ(fetched("http://203.0.113.7:81/"), std::string("200 through socks 4"));
    CHECK_EQ(seen.all(), std::string("v4 to 203.0.113.7:81 as [me] | GET / HTTP/1.1"));
    net::set_proxy_config({});
}

// A proxy that cannot be reached is passed over for the next one a script
// named, and comes last from then on; what could not be used is told.
void test_fallback()
{
    Seen seen;
    Server alive([&seen](platform::TcpSocket& client) {
        std::string const head = read_head(client);
        seen.add(first_line(head));
        answer(client, "the second proxy");
    });
    // A port nothing listens on: one that was listened on, and closed.
    std::uint16_t dead_port = 0;
    {
        std::optional<platform::TcpListener> gone = platform::TcpListener::listen_loopback();
        dead_port = gone->port();
    }
    std::vector<std::string> told;
    net::set_proxy_error_listener([&told](net::ProxyServer const& proxy, std::string const& error) {
        told.push_back(proxy.key().substr(0, 16) + ": " + error.substr(0, 30));
    });
    ui::install_proxy_script_evaluator();
    net::ProxyConfig config;
    config.mode = net::ProxyConfig::Mode::Script;
    config.script = "function FindProxyForURL(url, host) { return \"PROXY 127.0.0.1:" + std::to_string(dead_port) + "; PROXY 127.0.0.1:"
        + std::to_string(alive.port()) + "\"; }";
    net::set_proxy_config(config);
    net::Url const address = url_of("http://origin.test/");
    CHECK_EQ(net::proxies_for(address).front().port, dead_port);
    CHECK_EQ(fetched("http://origin.test/"), std::string("200 the second proxy"));
    CHECK_EQ(seen.all(), std::string("GET http://origin.test/ HTTP/1.1"));
    CHECK_EQ(told.size(), std::size_t { 1 });
    CHECK_EQ(told.empty() ? std::string() : told.front(), std::string("http://127.0.0.1: could not connect to the proxy"));
    // The one found down is tried last now.
    CHECK_EQ(net::proxies_for(address).front().port, alive.port());
    CHECK_EQ(net::proxies_for(address).back().port, dead_port);
    CHECK_EQ(fetched("http://origin.test/again"), std::string("200 the second proxy"));
    CHECK_EQ(told.size(), std::size_t { 1 });
    // New settings forget which were down.
    config.bypass = { "elsewhere.test" };
    net::set_proxy_config(config);
    CHECK_EQ(net::proxies_for(address).front().port, dead_port);
    // With no other to fall back on, the fetch fails with what happened.
    config.script = "function FindProxyForURL(url, host) { return \"PROXY 127.0.0.1:" + std::to_string(dead_port) + "\"; }";
    net::set_proxy_config(config);
    CHECK_EQ(fetched("http://origin.test/"), std::string("error: could not connect to the proxy at 127.0.0.1:" + std::to_string(dead_port)));
    net::set_proxy_error_listener(nullptr);
    net::set_proxy_config({});
}

// Whether the proxy was asked for the page at this path since last looked
// at. (A browser fetches more than the page — the site's icon — and in its
// own time: what else the proxy saw, and when, is not this check's business.)
bool asked_for(Seen& seen, std::string_view path)
{
    return seen.all().find("GET http://origin.test" + std::string(path) + " HTTP/1.1") != std::string::npos;
}

// The reader's settings reach the network: set on the settings page, the
// way a reader sets them, a page that can be had only through the proxy is
// had. What the system names is followed while the settings say to follow
// it, and a proxy the browser was started with stands in place of both.
void test_settings()
{
    Seen seen;
    Server proxy([&seen](platform::TcpSocket& client) {
        std::string const head = read_head(client);
        seen.add(first_line(head));
        std::string const body = "<!doctype html><title>Through</title><p>came through the proxy</p>";
        send_text(client, "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nCache-Control: no-store\r\nContent-Length: " + std::to_string(body.size())
                + "\r\nConnection: close\r\n\r\n" + body);
    });
    ui::ShellLoader loader;
    ui::Browser browser(loader, ui::Theme {}, 800, 600);
    auto const go = [&browser](std::string const& address) {
        browser.open(url_of(address));
        auto const started = std::chrono::steady_clock::now();
        while (browser.has_pending_load() && std::chrono::steady_clock::now() - started < std::chrono::seconds(20))
            browser.tick();
        return browser.page_title();
    };
    std::string const place = "127.0.0.1%3A" + std::to_string(proxy.port());

    // As a new profile has it: the system's, which names none here. The
    // host is no host, so the page cannot be had.
    CHECK(net::proxy_config().mode == net::ProxyConfig::Mode::Direct);
    CHECK(go("http://origin.test/one") != "Through");
    CHECK(!asked_for(seen, "/one"));

    // Set by hand, on the page.
    go("about:settings?section=general");
    go("about:settings?section=general&set=proxy&to=manual");
    CHECK(net::proxy_config().mode == net::ProxyConfig::Mode::Direct); // no server is named yet
    go("about:settings?section=general&set=proxy-http&to=" + place);
    CHECK(net::proxy_config().mode == net::ProxyConfig::Mode::Manual);
    CHECK(net::proxy_config().http && net::proxy_config().http->port == proxy.port());
    CHECK(browser.page_text().find("Proxy for http addresses") != std::string::npos);
    CHECK_EQ(go("http://origin.test/two"), std::string("Through"));
    CHECK(asked_for(seen, "/two"));
    // An address that is none is refused, and the proxy in use stays.
    go("about:settings?section=general");
    go("about:settings?section=general&set=proxy-http&to=ftp%3A%2F%2Fold.test");
    CHECK(browser.page_text().find("That is not a proxy's address.") != std::string::npos);
    CHECK(net::proxy_config().http && net::proxy_config().http->port == proxy.port());

    // No proxy: the page cannot be had again.
    go("about:settings?section=general&set=proxy&to=none");
    CHECK(net::proxy_config().mode == net::ProxyConfig::Mode::Direct);
    CHECK(go("http://origin.test/three") != "Through");
    CHECK(!asked_for(seen, "/three"));

    // The system's: none until the browser is told what the system names.
    go("about:settings?section=general");
    go("about:settings?section=general&set=proxy&to=system");
    CHECK(net::proxy_config().mode == net::ProxyConfig::Mode::Direct);
    browser.set_system_proxy(manual(proxy.as(Kind::Http)));
    CHECK(net::proxy_config().mode == net::ProxyConfig::Mode::Manual);
    CHECK_EQ(go("http://origin.test/four"), std::string("Through"));
    CHECK(asked_for(seen, "/four"));
    go("about:settings?section=general");
    // (Read from the page's markup: laid out, an address may be broken over two lines.)
    CHECK(browser.page_html().find("Your system's: http://127.0.0.1:" + std::to_string(proxy.port()) + " for http.") != std::string::npos);

    // Started with a proxy of its own (here: none), that is what is used,
    // and the page says so; taken back, the settings are in use again.
    browser.set_proxy_override(net::ProxyConfig {});
    CHECK(net::proxy_config().mode == net::ProxyConfig::Mode::Direct);
    CHECK(go("http://origin.test/five") != "Through");
    CHECK(!asked_for(seen, "/five"));
    go("about:settings?section=general");
    CHECK(browser.page_html().find("Sashfold was started with its own proxy setting") != std::string::npos);
    CHECK(browser.page_html().find("Your system's:") == std::string::npos); // what is not in use is not said to be
    browser.set_proxy_override(std::nullopt);
    CHECK_EQ(go("http://origin.test/six"), std::string("Through"));
    CHECK(asked_for(seen, "/six"));
    net::set_proxy_config({});
}

}

int main()
{
    test_addresses();
    test_bypass();
    test_routes();
    test_script();
    test_forwarding();
    test_connect();
    test_socks();
    test_fallback();
    test_settings();
    return sashfold::test::report("proxy");
}
