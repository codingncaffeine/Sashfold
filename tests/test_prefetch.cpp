#include "Test.h"

#include "net/Filters.h"
#include "net/Http.h"
#include "net/Url.h"
#include "platform/Net.h"
#include "ui/ShellLoader.h"

#include <filesystem>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// A page's resources asked for AHEAD of the page's own asking (ShellLoader::
// prefetch): fetched together on the pool's threads, claimed by the request
// that follows instead of being fetched again, and still judged — by the
// lists before anything leaves, by the page's guard where a redirect ended.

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

// A loopback server that takes every connection on a thread of its own,
// waits `delay_ms`, and answers with the path asked for as the body — or,
// for /hop, with a redirect to /landed. It remembers every path asked for.
class SlowServer {
public:
    explicit SlowServer(int delay_ms)
        : m_listener(*platform::TcpListener::listen_loopback())
        , m_delay_ms(delay_ms)
        , m_thread([this] { run(); })
    {
    }

    ~SlowServer()
    {
        m_stop = true;
        if (auto poke = platform::TcpSocket::connect("127.0.0.1", m_listener.port()))
            poke->close();
        m_thread.join();
        for (std::thread& handler : m_handlers)
            handler.join();
    }

    net::Url url(std::string const& path) const
    {
        return *net::parse_url("http://127.0.0.1:" + std::to_string(m_listener.port()) + path);
    }

    std::vector<std::string> asked() const
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return m_asked;
    }

    // The head of the request last made for a path, as it came.
    std::string head_of(std::string const& path) const
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        auto const found = m_heads.find(path);
        return found == m_heads.end() ? std::string() : found->second;
    }

private:
    void run()
    {
        for (;;) {
            auto client = m_listener.accept();
            if (!client || m_stop)
                return;
            auto held = std::make_shared<platform::TcpSocket>(std::move(*client));
            m_handlers.emplace_back([this, held] { serve(*held); });
        }
    }

    void serve(platform::TcpSocket& client)
    {
        std::optional<std::string> const head = read_request(client);
        if (!head)
            return;
        std::string const path = head->substr(4, head->find(' ', 4) - 4);
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            m_asked.push_back(path);
            m_heads[path] = *head;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(m_delay_ms));
        std::string response;
        if (path == "/hop") {
            response = "HTTP/1.1 302 Found\r\nLocation: /landed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        } else {
            std::string const body = "body of " + path;
            response = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nCache-Control: no-store\r\nContent-Length: "
                + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        }
        (void)client.send_all(reinterpret_cast<std::uint8_t const*>(response.data()), response.size());
        client.close();
    }

    platform::TcpListener m_listener;
    int m_delay_ms;
    std::atomic<bool> m_stop = false;
    mutable std::mutex m_mutex;
    std::vector<std::string> m_asked;
    std::map<std::string, std::string> m_heads;
    std::vector<std::thread> m_handlers;
    std::thread m_thread; // last: everything above is ready when it starts
};

std::string body_of(net::FetchResult const& result)
{
    return result.response ? std::string(result.response->body.begin(), result.response->body.end()) : "error: " + result.error;
}

double ms_since(std::chrono::steady_clock::time_point from)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
}

std::size_t count_of(std::vector<std::string> const& asked, std::string const& path)
{
    std::size_t count = 0;
    for (std::string const& one : asked)
        count += one == path ? 1 : 0;
    return count;
}

}

int main()
{
    // Every request says what it is for, how it was made and how far it
    // goes (Fetch Metadata), and asks for what its destination takes: a
    // navigation the reader made, a picture and a font of the same origin,
    // and a picture a page elsewhere asks for.
    {
        SlowServer server(0);
        ui::ShellLoader loader;
        net::Url const page = server.url("/page");
        net::Url const elsewhere = *net::parse_url("https://example.test/");
        (void)loader.load(server.url("/doc"), "", false);
        (void)loader.load_subresource(server.url("/pic"), page, page.serialize(), net::ResourceKind::Image);
        (void)loader.load_subresource(server.url("/face"), page, page.serialize(), net::ResourceKind::Font);
        (void)loader.load_subresource(server.url("/far"), elsewhere, elsewhere.serialize(), net::ResourceKind::Image);
        auto const says = [&](std::string const& path, std::string const& line) {
            bool const found = server.head_of(path).find("\r\n" + line + "\r\n") != std::string::npos;
            if (!found)
                std::cerr << path << " lacks " << line << "\n";
            return found;
        };
        CHECK(says("/doc", "Sec-Fetch-Dest: document") && says("/doc", "Sec-Fetch-Mode: navigate") && says("/doc", "Sec-Fetch-Site: none")
            && says("/doc", "Sec-Fetch-User: ?1") && says("/doc", "Upgrade-Insecure-Requests: 1"));
        // Every request names its reader's languages: servers refuse one that does not.
        CHECK(says("/doc", "Accept-Language: en-US,en;q=0.5") && says("/pic", "Accept-Language: en-US,en;q=0.5"));
        CHECK(says("/pic", "Sec-Fetch-Dest: image") && says("/pic", "Sec-Fetch-Mode: no-cors") && says("/pic", "Sec-Fetch-Site: same-origin")
            && says("/pic", "Accept: image/webp,image/png,image/svg+xml,image/*;q=0.8,*/*;q=0.5"));
        CHECK(server.head_of("/pic").find("Sec-Fetch-User") == std::string::npos);
        CHECK(says("/face", "Sec-Fetch-Dest: font") && says("/face", "Sec-Fetch-Mode: cors"));
        CHECK(says("/far", "Sec-Fetch-Site: cross-site"));
        // A frame's own requests are told from the frame's document and
        // not from the page around it (Fetch §4.1, the request's client):
        // to its own origin they are same-origin and carry its address as
        // their Referer, whatever site the page is. The same request with
        // no document named is the page's: cross-site.
        net::RequestGuard from_frame;
        from_frame.client = server.url("/frame");
        net::ResourceRequest const asked;
        (void)loader.load_subresource(server.url("/inframe"), elsewhere, "", net::ResourceKind::Script, from_frame);
        (void)loader.load_resource(server.url("/xhr"), elsewhere, "", asked, from_frame, "");
        (void)loader.load_resource(server.url("/pagexhr"), elsewhere, "", asked, net::RequestGuard {}, "");
        CHECK(says("/inframe", "Sec-Fetch-Site: same-origin") && says("/inframe", "Referer: " + server.url("/frame").serialize()));
        CHECK(says("/xhr", "Sec-Fetch-Site: same-origin") && says("/xhr", "Referer: " + server.url("/frame").serialize()));
        CHECK(says("/pagexhr", "Sec-Fetch-Site: cross-site"));
        CHECK(says("/xhr", "Accept-Language: en-US,en;q=0.5"));
        CHECK(server.head_of("/pagexhr").find("Referer:") == std::string::npos);
        // Global Privacy Control, on unless turned off: on every kind of
        // request, and on none once the reader turns it off.
        CHECK(says("/doc", "Sec-GPC: 1") && says("/pic", "Sec-GPC: 1") && says("/far", "Sec-GPC: 1") && says("/xhr", "Sec-GPC: 1"));
        net::set_global_privacy_control(false);
        (void)loader.load(server.url("/doc-off"), "", false);
        (void)loader.load_subresource(server.url("/pic-off"), page, page.serialize(), net::ResourceKind::Image);
        net::set_global_privacy_control(true);
        CHECK(server.head_of("/doc-off").find("Sec-GPC") == std::string::npos);
        CHECK(server.head_of("/pic-off").find("Sec-GPC") == std::string::npos);
        CHECK(says("/pic-off", "Sec-Fetch-Dest: image"));
    }

    // Six resources that each take 200 ms, asked for ahead and then asked
    // for by the page one after another: about 200 ms in all, not 1200 —
    // and the server was asked for each of them once.
    {
        SlowServer server(200);
        ui::ShellLoader loader;
        net::Url const page = server.url("/page");
        std::vector<std::string> const paths { "/a.css", "/b.js", "/c.png", "/d.png", "/e.png", "/f.woff2" };
        std::vector<net::ResourceKind> const kinds { net::ResourceKind::Stylesheet, net::ResourceKind::Script,
            net::ResourceKind::Image, net::ResourceKind::Image, net::ResourceKind::Image, net::ResourceKind::Font };
        auto const started = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < paths.size(); ++i)
            loader.prefetch(server.url(paths[i]), page, page.serialize(), kinds[i]);
        // Asking ahead waits for nothing.
        CHECK(ms_since(started) < 150);
        for (std::size_t i = 0; i < paths.size(); ++i)
            CHECK_EQ(body_of(loader.load_subresource(server.url(paths[i]), page, page.serialize(), kinds[i])), "body of " + paths[i]);
        double const took = ms_since(started);
        if (took < 190 || took >= 800)
            std::cerr << "six fetches of 200 ms took " << took << " ms\n";
        CHECK(took >= 190);
        CHECK(took < 800);
        std::vector<std::string> const asked = server.asked();
        CHECK_EQ(asked.size(), paths.size());
        for (std::string const& path : paths)
            CHECK_EQ(count_of(asked, path), std::size_t { 1 });
        // Claimed once: the same address asked for again is fetched again.
        CHECK_EQ(body_of(loader.load_subresource(server.url("/a.css"), page, page.serialize(), net::ResourceKind::Stylesheet)),
            std::string("body of /a.css"));
        CHECK_EQ(count_of(server.asked(), "/a.css"), std::size_t { 2 });
        // Asked for ahead as one kind, asked for by the page as another: not
        // the same request, and the page's own goes out.
        loader.prefetch(server.url("/as-image"), page, page.serialize(), net::ResourceKind::Image);
        CHECK_EQ(body_of(loader.load_subresource(server.url("/as-image"), page, page.serialize(), net::ResourceKind::Script)),
            std::string("body of /as-image"));
    }

    // What the lists refuse is never asked for ahead, and a local file or a
    // data: address is nobody's to fetch on a thread.
    {
        SlowServer server(10);
        ui::ShellLoader loader;
        net::Blocklists lists;
        lists.add(net::FilterList::parse("/tracker.js\n", "test"));
        loader.set_blocklists(std::move(lists));
        net::Url const page = server.url("/page");
        loader.prefetch(server.url("/tracker.js"), page, "", net::ResourceKind::Script);
        loader.prefetch(*net::parse_url("file:///etc/hostname"), page, "", net::ResourceKind::Image);
        loader.prefetch(*net::parse_url("data:text/plain,hello"), page, "", net::ResourceKind::Image);
        loader.prefetch(server.url("/fine.js"), page, "", net::ResourceKind::Script);
        CHECK_EQ(body_of(loader.load_subresource(server.url("/fine.js"), page, "", net::ResourceKind::Script)),
            std::string("body of /fine.js"));
        CHECK(body_of(loader.load_subresource(server.url("/tracker.js"), page, "", net::ResourceKind::Script)).starts_with("error: blocked by test"));
        CHECK_EQ(count_of(server.asked(), "/tracker.js"), std::size_t { 0 });
        CHECK_EQ(server.asked().size(), std::size_t { 1 });
    }

    // A redirect followed ahead of the page's asking was judged by the lists
    // alone; where it ended is judged by the page's guard when it is claimed.
    {
        SlowServer server(10);
        ui::ShellLoader loader;
        net::Url const page = server.url("/page");
        net::RequestGuard strict;
        strict.refusal = [](net::Url const& url, bool) -> std::optional<std::string> {
            if (url.serialize_path() == "/landed")
                return "refused by the page's policy";
            return std::nullopt;
        };
        loader.prefetch(server.url("/hop"), page, "", net::ResourceKind::Image);
        CHECK_EQ(body_of(loader.load_subresource(server.url("/hop"), page, "", net::ResourceKind::Image, strict)),
            std::string("error: refused by the page's policy"));
        // With no such guard it is what it is.
        loader.prefetch(server.url("/hop"), page, "", net::ResourceKind::Image);
        CHECK_EQ(body_of(loader.load_subresource(server.url("/hop"), page, "", net::ResourceKind::Image)), std::string("body of /landed"));
    }

    // A loader that goes away with fetches asked for and never claimed.
    {
        SlowServer server(100);
        {
            ui::ShellLoader loader;
            net::Url const page = server.url("/page");
            for (int i = 0; i < 12; ++i)
                loader.prefetch(server.url("/unclaimed-" + std::to_string(i)), page, "", net::ResourceKind::Image);
        }
        CHECK(server.asked().size() <= 12);
    }

    // A script asked for ahead is told to whoever wants it parsed the moment
    // it has come, on the fetching thread, once: a second asking for the same
    // fetch on its way says nothing, and the page still claims the result.
    {
        SlowServer server(10);
        ui::ShellLoader loader;
        net::Url const page = server.url("/page");
        std::mutex told_mutex;
        std::vector<std::string> told;
        auto tell = [&told_mutex, &told](net::FetchResult const& result) {
            std::lock_guard<std::mutex> const lock(told_mutex);
            told.push_back(result.response ? std::string(result.response->body.begin(), result.response->body.end()) : std::string("no response"));
        };
        std::shared_ptr<net::FetchTicket> const ticket = loader.prefetch(server.url("/arrives.js"), page, "", net::ResourceKind::Script, {}, tell);
        loader.prefetch(server.url("/arrives.js"), page, "", net::ResourceKind::Script, {}, tell);
        CHECK(ticket != nullptr && ticket->wait_for(5000));
        {
            std::lock_guard<std::mutex> const lock(told_mutex);
            CHECK_EQ(told.size(), std::size_t { 1 });
            CHECK(!told.empty() && told.front() == "body of /arrives.js");
        }
        CHECK_EQ(body_of(loader.load_subresource(server.url("/arrives.js"), page, "", net::ResourceKind::Script)),
            std::string("body of /arrives.js"));
        CHECK_EQ(count_of(server.asked(), "/arrives.js"), std::size_t { 1 });
    }

    // Mixed Content: a secure page's script, stylesheet or fetch over an
    // insecure connection is refused before anything is asked; its picture
    // is asked for over HTTPS instead (here a host that does not exist, so
    // the error names the upgraded address, not mixed content); this
    // machine is exempt, and an insecure page is not judged at all.
    {
        SlowServer server(0);
        ui::ShellLoader loader;
        net::Url const secure_page = *net::parse_url("https://example.test/", nullptr);
        net::Url const plain_page = *net::parse_url("http://example.test/", nullptr);
        net::Url const insecure_script = *net::parse_url("http://insecure.invalid/x.js", nullptr);
        net::Url const insecure_picture = *net::parse_url("http://insecure.invalid/x.png", nullptr);
        std::string const script = body_of(loader.load_subresource(insecure_script, secure_page, "", net::ResourceKind::Script));
        CHECK(script.find("mixed content") != std::string::npos);
        net::ResourceRequest fetch_request;
        net::FetchResult const fetched = loader.load_resource(insecure_script, secure_page, "", fetch_request);
        CHECK(!fetched.response && fetched.error.find("mixed content") != std::string::npos);
        std::string const picture = body_of(loader.load_subresource(insecure_picture, secure_page, "", net::ResourceKind::Image));
        CHECK(picture.find("mixed content") == std::string::npos);
        std::string const from_plain = body_of(loader.load_subresource(insecure_script, plain_page, "", net::ResourceKind::Script));
        CHECK(from_plain.find("mixed content") == std::string::npos);
        // A frame's own address decides, when the guard names it.
        net::RequestGuard from_plain_frame;
        from_plain_frame.client = plain_page;
        std::string const in_frame = body_of(loader.load_subresource(insecure_script, secure_page, "", net::ResourceKind::Script, from_plain_frame));
        CHECK(in_frame.find("mixed content") == std::string::npos);
        // Local servers are trustworthy: a secure page may use one.
        CHECK_EQ(body_of(loader.load_subresource(server.url("/local.js"), secure_page, "", net::ResourceKind::Script)),
            std::string("body of /local.js"));
    }

    // The new-tab page plays a video file the reader chose; nothing else of
    // it, and no other page that is not a file itself, is handed a file.
    {
        ui::ShellLoader loader;
        std::filesystem::path const file = std::filesystem::absolute(std::filesystem::path(__FILE__));
        std::string named = file.generic_string();
        if (!named.starts_with("/"))
            named = "/" + named;
        net::Url const where = *net::parse_url("file://" + named, nullptr);
        auto const given = [&](char const* page, char const* destination) {
            net::ResourceRequest request;
            request.destination = destination;
            return loader.load_resource(where, *net::parse_url(page, nullptr), "", request).response.has_value();
        };
        CHECK(given("about:newtab", "video"));
        CHECK(given("about:newtab?customize=1", "audio"));
        CHECK(!given("about:newtab", ""));
        CHECK(!given("about:newtab", "script"));
        CHECK(!given("about:blank", "video"));
        CHECK(!given("https://example.test/newtab", "video"));
        CHECK(given(where.serialize().c_str(), "video"));
    }

    return test::report("prefetch");
}
