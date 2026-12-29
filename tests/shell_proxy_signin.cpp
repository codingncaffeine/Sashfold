// A proxy that wants to be signed in to, and an extension that answers for
// the reader — driven by a --script file as the browser's own --script mode
// drives it, against a proxy this program is itself: nothing here reaches a
// network. The proxy forwards nothing. To a request signed in as it wants
// (tunnel, key) it serves a page that says "signed in"; to any other it
// says 407 and how to sign in. The browser is started with it as its proxy,
// as --proxy would start it.
//
//   shell_proxy_signin --script <file> [--theme <themes/default.json>]
//
// The script is run three times, each against a proxy of its own (what was
// signed in with is remembered per proxy for as long as the program runs):
// by a whole shell, by one whose pages are in engines, and by one whose
// pages' engines each have a thread — where the request waits on one thread
// for an answer made on another. It passes when all three do, and when each
// proxy was asked what it should have been: the page first without signing
// in, then signed in, and the next page signed in from the start.
#include "net/Proxy.h"
#include "platform/Clipboard.h"
#include "platform/Net.h"
#include "text/FontManager.h"
#include "ui/Browser.h"
#include "ui/Script.h"
#include "ui/ShellLoader.h"
#include "ui/Theme.h"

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

constexpr char const* wanted = "Basic dHVubmVsOmtleQ=="; // tunnel:key

class SignInProxy {
public:
    SignInProxy()
        : m_listener(*platform::TcpListener::listen_loopback())
        , m_thread([this] { run(); })
    {
    }

    ~SignInProxy()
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

    // What it was asked for a path, in order: "-" for a request that was
    // not signed in, "+" for one that was as it wants, "x" for any other.
    std::string asked(std::string const& path)
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        std::string out;
        for (auto const& [address, signed_in] : m_asked) {
            if (address == "http://origin.test" + path)
                out += signed_in.empty() ? "-" : signed_in == wanted ? "+" : "x";
        }
        return out;
    }

private:
    void run()
    {
        for (;;) {
            std::optional<platform::TcpSocket> client = m_listener.accept();
            if (!client || m_stop)
                return;
            std::string head;
            while (!head.ends_with("\r\n\r\n")) {
                std::uint8_t byte = 0;
                if (client->receive(&byte, 1) <= 0)
                    break;
                head.push_back(static_cast<char>(byte));
            }
            // "GET http://host/path HTTP/1.1": the address is the second word.
            std::string const line = head.substr(0, head.find("\r\n"));
            std::size_t const first = line.find(' ');
            std::size_t const second = first == std::string::npos ? first : line.find(' ', first + 1);
            std::string const address = first == std::string::npos ? line : line.substr(first + 1, second - first - 1);
            std::string signed_in;
            std::string const field = "\r\nProxy-Authorization: ";
            if (std::size_t const at = head.find(field); at != std::string::npos)
                signed_in = head.substr(at + field.size(), head.find("\r\n", at + 2) - at - field.size());
            {
                std::lock_guard<std::mutex> const lock(m_mutex);
                m_asked.emplace_back(address, signed_in);
            }
            std::string const page = "<!doctype html><title>Signed in</title><p>signed in</p>";
            std::string const answer = signed_in == wanted
                ? "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nCache-Control: no-store\r\nContent-Length: " + std::to_string(page.size())
                    + "\r\nConnection: close\r\n\r\n" + page
                : std::string("HTTP/1.1 407 Proxy Authentication Required\r\nProxy-Authenticate: Basic realm=\"the tunnel\"\r\n"
                              "Content-Type: text/html\r\nContent-Length: 13\r\nConnection: close\r\n\r\n<p>locked</p>");
            client->send_all(reinterpret_cast<std::uint8_t const*>(answer.data()), answer.size());
        }
    }

    platform::TcpListener m_listener;
    std::mutex m_mutex;
    std::vector<std::pair<std::string, std::string>> m_asked;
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
        std::cerr << "usage: shell_proxy_signin --script <file> [--theme <file>]\n";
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
        SignInProxy proxy;
        bool passed = false;
        {
            ui::ShellLoader loader;
            ui::Browser browser(loader, theme, 1000, 700);
            loader.set_extensions(browser.extension_store());
            browser.set_proxy_override(proxy.settings());
            if (threads)
                browser.set_page_threads([] {});
            browser.set_pages_in_engines(in_engines);
            platform::write_clipboard_text({});
            passed = ui::run_script(browser, script, false, std::cout).ok();
        }
        // What the proxy itself saw: the page asked for once without
        // signing in and once signed in, and the next one signed in at once.
        std::string const first = proxy.asked("/secret");
        std::string const next = proxy.asked("/again");
        if (first != "-+" || next != "+") {
            std::cout << "FAIL the proxy was asked for /secret as \"" << first << "\" (expected \"-+\") and for /again as \"" << next
                      << "\" (expected \"+\")\n";
            passed = false;
        }
        return passed;
    };
    if (!run(false, false))
        return 1;
    std::cout << "again, each tab's page in an engine of its own:\n";
    if (!run(true, false))
        return 1;
    std::cout << "again, each page's engine on a thread of its own:\n";
    return run(true, true) ? 0 : 1;
}
