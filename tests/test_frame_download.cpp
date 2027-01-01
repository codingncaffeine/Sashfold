#include "Test.h"

#include "net/Url.h"
#include "platform/Net.h"
#include "ui/Browser.h"
#include "ui/ShellLoader.h"
#include "ui/Theme.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

// A frame whose document is a file to save: the page is done without waiting
// for the file, which is written as it arrives and arrives whole even when
// the page is left; and a sandbox that does not allow downloads gets none.

using namespace sashfold;

namespace {

std::string const half(200000, 'a');
std::string const rest(100000, 'b');

// Answers /file with half of it, and the rest once it is let go.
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
        released = true;
        if (auto poke = platform::TcpSocket::connect("127.0.0.1", m_listener.port()))
            poke->close();
        m_thread.join();
        for (std::thread& handler : m_handlers)
            handler.join();
    }
    net::Url url(std::string const& path) const { return *net::parse_url("http://127.0.0.1:" + std::to_string(m_listener.port()) + path); }

    std::atomic<bool> released = false;

private:
    void run()
    {
        for (;;) {
            auto client = m_listener.accept();
            if (!client || m_stop)
                return;
            m_handlers.emplace_back([this, held = std::make_shared<platform::TcpSocket>(std::move(*client))] { serve(*held); });
        }
    }
    void serve(platform::TcpSocket& client)
    {
        std::string request;
        std::uint8_t buffer[4096];
        while (request.find("\r\n\r\n") == std::string::npos) {
            std::ptrdiff_t const received = client.receive(buffer, sizeof buffer);
            if (received <= 0)
                return;
            request.append(reinterpret_cast<char const*>(buffer), static_cast<std::size_t>(received));
        }
        std::string const path = request.substr(4, request.find(' ', 4) - 4);
        auto const send = [&client](std::string const& text) {
            return client.send_all(reinterpret_cast<std::uint8_t const*>(text.data()), text.size());
        };
        auto const head = [](std::string const& type, std::size_t length) {
            return "HTTP/1.1 200 OK\r\nContent-Type: " + type + "\r\nCache-Control: no-store\r\nConnection: close\r\nContent-Length: "
                + std::to_string(length) + "\r\n\r\n";
        };
        if (path == "/file") {
            (void)send(head("application/octet-stream", half.size() + rest.size()) + half);
            while (!released)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            (void)send(rest);
        } else {
            std::string const sandbox = path == "/boxed" ? " sandbox=\"allow-scripts\"" : path == "/allowed" ? " sandbox=\"allow-downloads\"" : "";
            std::string const frame = path == "/next" ? "" : "<iframe hidden src=\"/file\"" + sandbox + "></iframe>";
            std::string const page = "<!doctype html><title>Waiting</title><script>onload = () => { document.title = 'Loaded'; };</script>" + frame;
            (void)send(head("text/html", page.size()) + page);
        }
        client.close();
    }

    platform::TcpListener m_listener;
    std::atomic<bool> m_stop = false;
    std::vector<std::thread> m_handlers;
    std::thread m_thread; // last: everything above is ready when it starts
};

template<typename Done> bool turn_until(ui::Browser& browser, Done const& done)
{
    auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < until) {
        if (done())
            return true;
        browser.tick();
        browser.run_scripts();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
}

}

int main()
{
    std::filesystem::path const folder = std::filesystem::temp_directory_path() / "sashfold-test-frame-download";
    for (std::string const path : { "/page", "/allowed", "/boxed" }) {
        std::error_code error;
        std::filesystem::remove_all(folder, error);
        std::filesystem::create_directories(folder, error);
        Server server;
        ui::ShellLoader loader;
        ui::Browser browser(loader, ui::Theme {}, 800, 600);
        browser.set_downloads_directory(folder.string());
        bool const saved = path != "/boxed";

        // The page is whole while its frame's file is not.
        browser.open(server.url(path));
        CHECK(turn_until(browser, [&] { return browser.page_title() == "Loaded"; }));
        CHECK(!server.released);
        CHECK_EQ(browser.downloads(), std::string(saved ? "file [downloading]" : ""));

        // The reader goes elsewhere, and the file comes all the same.
        browser.open(server.url("/next"));
        CHECK(turn_until(browser, [&] { return browser.page_title() == "Loaded" && !browser.has_pending_load(); }));
        server.released = true;
        if (saved) {
            CHECK(turn_until(browser, [&] { return browser.downloads() == "file"; }));
            CHECK_EQ(browser.downloads(), std::string("file"));
            CHECK_EQ(std::filesystem::file_size(folder / "file", error), half.size() + rest.size());
        } else {
            CHECK(std::filesystem::is_empty(folder));
        }
        if (sashfold::test::g_failures != 0)
            std::cerr << "  (" << path << ")\n";
    }
    std::error_code error;
    std::filesystem::remove_all(folder, error);
    return sashfold::test::report("test_frame_download");
}
