// Cross-origin policies through the window's loader: Fetch's
// cross-origin resource policy check on what a page loads without CORS,
// a document's embedder policy (COEP) asking every cross-origin resource
// to opt in, the headers' parsing, and cross-origin isolation.

#include "Test.h"
#include "net/Csp.h"
#include "net/Filters.h"
#include "net/Http.h"
#include "net/Url.h"
#include "platform/Net.h"
#include "ui/ShellLoader.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace sashfold;

namespace {

std::optional<std::string> read_request(platform::TcpSocket& client)
{
    std::string head;
    std::uint8_t buffer[4096];
    while (head.find("\r\n\r\n") == std::string::npos) {
        std::ptrdiff_t const received = client.receive(buffer, sizeof buffer);
        if (received <= 0)
            return std::nullopt;
        head.append(reinterpret_cast<char const*>(buffer), static_cast<std::size_t>(received));
    }
    return head;
}

// A loopback server: /corp-<value> answers with that
// Cross-Origin-Resource-Policy, anything else with none.
class Server {
public:
    Server()
        : m_listener(*platform::TcpListener::listen_loopback())
        , m_thread([this] { run(); })
    {
    }
    ~Server()
    {
        m_stop = true;
        if (auto poke = platform::TcpSocket::connect("127.0.0.1", m_listener.port()))
            poke->close();
        m_thread.join();
    }
    std::string base(std::string const& host) const { return "http://" + host + ":" + std::to_string(m_listener.port()); }

private:
    void run()
    {
        for (;;) {
            auto client = m_listener.accept();
            if (!client || m_stop)
                return;
            std::optional<std::string> const head = read_request(*client);
            if (!head)
                continue;
            std::string const path = head->substr(4, head->find(' ', 4) - 4);
            std::string extra;
            if (path.rfind("/corp-", 0) == 0)
                extra = "Cross-Origin-Resource-Policy: " + path.substr(6) + "\r\n";
            std::string const body = "body of " + path;
            std::string const response = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nCache-Control: no-store\r\n" + extra
                + "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            (void)client->send_all(reinterpret_cast<std::uint8_t const*>(response.data()), response.size());
            client->close();
        }
    }
    platform::TcpListener m_listener;
    std::atomic<bool> m_stop = false;
    std::thread m_thread;
};

} // namespace

int main()
{
    using net::EmbedderPolicy;
    // --- Parsing ---
    CHECK(net::embedder_policy_of({ { "Cross-Origin-Embedder-Policy", "require-corp" } }) == EmbedderPolicy::RequireCorp);
    CHECK(net::embedder_policy_of({ { "cross-origin-embedder-policy", " credentialless;report-to=\"r\"" } }) == EmbedderPolicy::Credentialless);
    CHECK(net::embedder_policy_of({ { "Cross-Origin-Embedder-Policy", "require-corp" }, { "Cross-Origin-Embedder-Policy", "require-corp" } })
        == EmbedderPolicy::UnsafeNone); // twice: not understood
    CHECK(net::embedder_policy_of({ { "Cross-Origin-Embedder-Policy", "\"require-corp\"" } }) == EmbedderPolicy::UnsafeNone);
    CHECK(net::opener_policy_of({ { "Cross-Origin-Opener-Policy", "same-origin" } }) == net::OpenerPolicy::SameOrigin);
    net::Url const secure = *net::parse_url("https://example.com/");
    net::Url const plain = *net::parse_url("http://example.com/");
    CHECK(net::cross_origin_isolated(net::OpenerPolicy::SameOrigin, EmbedderPolicy::RequireCorp, secure));
    CHECK(!net::cross_origin_isolated(net::OpenerPolicy::SameOrigin, EmbedderPolicy::RequireCorp, plain));
    CHECK(!net::cross_origin_isolated(net::OpenerPolicy::SameOriginAllowPopups, EmbedderPolicy::RequireCorp, secure));
    CHECK(!net::cross_origin_isolated(net::OpenerPolicy::SameOrigin, EmbedderPolicy::UnsafeNone, secure));
    // same-site never lets an http page have an https resource.
    CHECK(net::corp_refusal(plain, EmbedderPolicy::UnsafeNone, *net::parse_url("https://example.com/x"),
              { { "Cross-Origin-Resource-Policy", "same-site" } })
              .has_value());

    // --- Through the loader ---
    Server server;
    ui::ShellLoader loader;
    std::string const same_origin = server.base("127.0.0.1");
    std::string const same_site = "http://127.0.0.1:1"; // another port of the same host
    std::string const cross_site = "http://localhost:1";
    auto loads = [&](std::string const& page, EmbedderPolicy policy, std::string const& path, net::ResourceKind kind = net::ResourceKind::Image) {
        net::ContentSecurityPolicy document(*net::parse_url(page + "/page"));
        document.set_embedder_policy(policy);
        net::FetchResult const result = loader.load_subresource(*net::parse_url(same_origin + path), *net::parse_url(page + "/page"), "", kind,
            document.guard(kind));
        return result.response.has_value();
    };
    // Without an embedder policy: only the header's word counts.
    for (std::string const path : { "/plain", "/corp-same-origin", "/corp-same-site", "/corp-cross-origin" })
        CHECK(loads(same_origin, EmbedderPolicy::UnsafeNone, path));
    CHECK(!loads(same_site, EmbedderPolicy::UnsafeNone, "/corp-same-origin"));
    CHECK(loads(same_site, EmbedderPolicy::UnsafeNone, "/corp-same-site"));
    CHECK(loads(same_site, EmbedderPolicy::UnsafeNone, "/plain"));
    CHECK(!loads(cross_site, EmbedderPolicy::UnsafeNone, "/corp-same-origin"));
    CHECK(!loads(cross_site, EmbedderPolicy::UnsafeNone, "/corp-same-site"));
    CHECK(loads(cross_site, EmbedderPolicy::UnsafeNone, "/corp-cross-origin"));
    CHECK(loads(cross_site, EmbedderPolicy::UnsafeNone, "/plain"));
    CHECK(!loads(cross_site, EmbedderPolicy::UnsafeNone, "/corp-same-origin", net::ResourceKind::Stylesheet));
    // A CORS request (a font) is CORS's to judge, not this check's.
    CHECK(loads(cross_site, EmbedderPolicy::UnsafeNone, "/corp-same-origin", net::ResourceKind::Font));
    // require-corp: a cross-origin resource must say it may be embedded.
    CHECK(!loads(cross_site, EmbedderPolicy::RequireCorp, "/plain"));
    CHECK(!loads(same_site, EmbedderPolicy::RequireCorp, "/plain"));
    CHECK(loads(cross_site, EmbedderPolicy::RequireCorp, "/corp-cross-origin"));
    CHECK(loads(same_site, EmbedderPolicy::RequireCorp, "/corp-same-site"));
    CHECK(loads(same_origin, EmbedderPolicy::RequireCorp, "/plain"));

    return test::report("cross_origin");
}
