// Sites whose answers an extension rewrites on their way to the page
// (webRequest.filterResponseData), driven by a --script file as the
// browser's own --script mode drives it. The program is every site itself,
// as the proxy the browser is started with: nothing here reaches a network.
//
//   shell_response_filters --script <file> [--theme <themes/default.json>]
//
// The script is run three times: by a whole shell, by one whose pages are in
// engines, and by one whose pages' engines each have a thread, where the
// thread of a request waits for the thread of the extension.
#include "net/Proxy.h"
#include "platform/Clipboard.h"
#include "platform/Net.h"
#include "text/FontManager.h"
#include "ui/Browser.h"
#include "ui/Script.h"
#include "ui/ShellLoader.h"
#include "ui/Theme.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace sashfold;

namespace {

class Sites {
public:
    Sites()
        : m_listener(*platform::TcpListener::listen_loopback())
        , m_thread([this] { run(); })
    {
    }
    ~Sites()
    {
        // (A thread waiting in accept is woken by a connection.)
        m_stop = true;
        if (auto poke = platform::TcpSocket::connect("127.0.0.1", m_listener.port()))
            poke->close();
        m_thread.join();
    }

    net::ProxyConfig settings() const
    {
        net::ProxyConfig config;
        config.mode = net::ProxyConfig::Mode::Manual;
        config.fallback = net::parse_proxy_address("127.0.0.1:" + std::to_string(m_listener.port()));
        return config;
    }

    std::size_t asked(std::string const& path)
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return static_cast<std::size_t>(std::count(m_asked.begin(), m_asked.end(), path));
    }

private:
    static std::string page(std::string const& path)
    {
        if (path == "/page")
            return "<!doctype html><title>Site</title><p>the page as it was</p><script src=/never.js></script>";
        if (path == "/long")
            return std::string(std::size_t { 64 } * 1024, 'a') + std::string(1000, 'b');
        return path == "/empty" ? std::string() : path.substr(1);
    }

    void run()
    {
        for (;;) {
            std::optional<platform::TcpSocket> client = m_listener.accept();
            if (!client || m_stop)
                return;
            std::string head;
            std::uint8_t byte = 0;
            while (!head.ends_with("\r\n\r\n") && client->receive(&byte, 1) > 0)
                head.push_back(static_cast<char>(byte));
            // "GET http://host/path HTTP/1.1": the address is the second word.
            std::size_t const first = head.find(' ');
            if (first == std::string::npos)
                continue;
            std::string const address = head.substr(first + 1, head.find(' ', first + 1) - first - 1);
            std::string const path = address.substr(std::min(address.size(), address.find('/', 7)));
            {
                std::lock_guard<std::mutex> const lock(m_mutex);
                m_asked.push_back(path);
            }
            std::string const body = page(path);
            std::string const answer = std::string(path == "/from" ? "HTTP/1.1 302 Found\r\nLocation: /to\r\n" : "HTTP/1.1 200 OK\r\n")
                + "Content-Type: text/html\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nContent-Length: "
                + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            client->send_all(reinterpret_cast<std::uint8_t const*>(answer.data()), answer.size());
        }
    }

    platform::TcpListener m_listener;
    std::mutex m_mutex;
    std::vector<std::string> m_asked;
    std::atomic<bool> m_stop = false;
    std::thread m_thread;
};

}

int main(int argc, char** argv)
{
    std::string script;
    std::string theme_path;
    for (int i = 1; i < argc; ++i) {
        std::string const arg = argv[i];
        if (arg == "--script" && i + 1 < argc)
            script = argv[++i];
        else if (arg == "--theme" && i + 1 < argc)
            theme_path = argv[++i];
    }
    if (script.empty()) {
        std::cerr << "usage: shell_response_filters --script <file> [--theme <file>]\n";
        return 2;
    }
    // As the browser's --script: the built-in face alone, the process's own
    // clipboard, and no sound server to reach.
    text::FontManager::instance().set_system_fonts(false);
    platform::use_process_clipboard(true);
#ifdef _WIN32
    _putenv_s("PULSE_SERVER", "unix:/nonexistent/sashfold-headless");
#else
    setenv("PULSE_SERVER", "unix:/nonexistent/sashfold-headless", 1);
#endif
    ui::Theme theme;
    if (!theme_path.empty()) {
        std::vector<std::string> problems;
        theme = ui::Theme::load(theme_path, &problems).value_or(ui::Theme {});
    }
    auto const run = [&](bool in_engines, bool threads) {
        Sites sites;
        ui::ShellLoader loader;
        ui::Browser browser(loader, theme, 1000, 700);
        loader.set_extensions(browser.extension_store());
        browser.set_proxy_override(sites.settings());
        if (threads)
            browser.set_page_threads([] {});
        browser.set_pages_in_engines(in_engines);
        platform::write_clipboard_text({});
        if (!ui::run_script(browser, script, false, std::cout).ok())
            return false;
        // A script an extension took out of a page is not asked for ahead
        // of the page's own reading either.
        if (sites.asked("/page") != 1 || sites.asked("/never.js") != 0) {
            std::cout << "FAIL the page was asked for " << sites.asked("/page") << " times, and the script taken out of it " << sites.asked("/never.js") << "\n";
            return false;
        }
        return true;
    };
    if (!run(false, false))
        return 1;
    std::cout << "again, each tab's page in an engine of its own:\n";
    if (!run(true, false))
        return 1;
    std::cout << "again, each page's engine on a thread of its own:\n";
    return run(true, true) ? 0 : 1;
}
