// Sites that want signing in to (a 401), driven by a --script file as the
// browser's own --script mode drives it. The program is every site itself,
// as the proxy the browser is started with: nothing here reaches a network.
//
//   shell_site_signin --script <file> [--theme <themes/default.json>] [--threads] [--update-goldens]
//
// What is under /members/ is served to me:secret (realm "the members"), what
// is under /vault/ to key:open (realm "the vault"), and the rest to anybody.
//
// With --threads the script is run once, by a shell whose pages have threads
// of their own: there the reader is asked, and the request waits. Without, it
// is run by a whole shell, by one whose pages are in engines, and by one
// whose engines have threads, with the answers planned; and then what each
// server was asked is checked, and that clearing the cookies forgets it all.
#include "core/Bitmap.h"
#include "core/Png.h"
#include "net/HttpAuth.h"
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
#include <utility>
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

    // What was asked for an address, in order: "-" without signing in, "+"
    // signed in as it wants, "x" with anything else.
    std::string asked(std::string const& address)
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        std::string out;
        for (auto const& [one, how] : m_asked) {
            if (one == address)
                out.push_back(how);
        }
        return out;
    }

private:
    static std::string page(std::string const& address)
    {
        std::string const start = "<!doctype html><title>Site</title>";
        if (address.ends_with("/two-scripts"))
            return start + "<p id=said>none</p><script src=/vault/a.js></script><script src=/vault/b.js></script>";
        if (address.ends_with("/from-elsewhere"))
            return start + "<p id=said>nothing came</p><script src=http://members.test/vault/a.js></script><p>the end</p>";
        if (address.ends_with("/made-picture"))
            return start + "<p id=said>loads</p><script>const made = new Image(); made.onload = () => { document.getElementById('said').textContent += ' one'; };"
                + " made.src = '/made.png'; document.body.append(made);</script>";
        if (address.ends_with(".png")) {
            std::vector<std::uint8_t> const png = encode_png(Bitmap(4, 4, Color::rgb(0x20, 0x80, 0x20)));
            return std::string(png.begin(), png.end());
        }
        if (address.ends_with(".js"))
            return "document.getElementById('said').textContent += ' " + address.substr(address.size() - 4, 1) + "';";
        if (address.find("/members/") != std::string::npos)
            return start + "<p>welcome, me</p><p id=where></p><script>document.getElementById('where').textContent = 'at ' + document.URL + ' end';</script>";
        return start + "<p>open to all</p>";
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
            std::string sent;
            std::string const field = "\r\nAuthorization: ";
            if (std::size_t const at = head.find(field); at != std::string::npos)
                sent = head.substr(at + field.size(), head.find("\r\n", at + 2) - at - field.size());
            bool const members = address.find("/members/") != std::string::npos;
            bool const vault = address.find("/vault/") != std::string::npos;
            std::string const wanted = members ? "Basic bWU6c2VjcmV0" : vault ? "Basic a2V5Om9wZW4=" : "";
            bool const let_in = wanted.empty() || sent == wanted;
            {
                std::lock_guard<std::mutex> const lock(m_mutex);
                m_asked.emplace_back(address, sent.empty() ? '-' : let_in && !wanted.empty() ? '+' : 'x');
            }
            std::string const body = let_in ? page(address) : "<!doctype html><title>No</title><p>for members only</p>";
            std::string const type = let_in && address.ends_with(".js") ? "text/javascript"
                : let_in && address.ends_with(".png")                              ? "image/png"
                                                                                   : "text/html";
            std::string const answer = std::string(let_in ? "HTTP/1.1 200 OK\r\n" : "HTTP/1.1 401 Unauthorized\r\n")
                + (let_in ? std::string() : "WWW-Authenticate: Basic realm=\"" + std::string(members ? "the members" : "the vault") + "\"\r\n")
                + "Content-Type: " + type + "\r\nCache-Control: no-store\r\nContent-Length: " + std::to_string(body.size())
                + "\r\nConnection: close\r\n\r\n" + body;
            client->send_all(reinterpret_cast<std::uint8_t const*>(answer.data()), answer.size());
        }
    }

    platform::TcpListener m_listener;
    std::mutex m_mutex;
    std::vector<std::pair<std::string, char>> m_asked;
    std::atomic<bool> m_stop = false;
    std::thread m_thread;
};

}

int main(int argc, char** argv)
{
    std::string script;
    std::string theme_path;
    bool only_threads = false;
    bool update_goldens = false;
    for (int i = 1; i < argc; ++i) {
        std::string const arg = argv[i];
        if (arg == "--script" && i + 1 < argc)
            script = argv[++i];
        else if (arg == "--theme" && i + 1 < argc)
            theme_path = argv[++i];
        else if (arg == "--threads")
            only_threads = true;
        else if (arg == "--update-goldens")
            update_goldens = true;
    }
    if (script.empty()) {
        std::cerr << "usage: shell_site_signin --script <file> [--theme <file>] [--threads] [--update-goldens]\n";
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
        bool passed = false;
        auto const expect = [&](std::string const& what, std::string const& actual, std::string const& expected) {
            if (actual == expected)
                return;
            std::cout << "FAIL " << what << ": \"" << actual << "\" (expected \"" << expected << "\")\n";
            passed = false;
        };
        ui::ShellLoader loader;
        ui::Browser browser(loader, theme, 1000, 700);
        loader.set_extensions(browser.extension_store());
        browser.set_proxy_override(sites.settings());
        if (threads)
            browser.set_page_threads([] {});
        browser.set_pages_in_engines(in_engines);
        platform::write_clipboard_text({});
        passed = ui::run_script(browser, script, update_goldens, std::cout).ok();
        if (only_threads) {
            expect("the vault's scripts were asked for", sites.asked("http://members.test/vault/a.js") + sites.asked("http://members.test/vault/b.js"), "-+-+");
            return passed;
        }
        // Declined; then wrong, then right; then sent from the start.
        expect("/members/one was asked for", sites.asked("http://members.test/members/one"), "--x+");
        expect("/members/two was asked for", sites.asked("http://members.test/members/two"), "+");
        // What an address brings goes once it is asked for.
        expect("the other site was asked for", sites.asked("http://other.test/members/three"), "-+");
        // What one site has of another's is not asked about.
        expect("the vault was asked for from elsewhere", sites.asked("http://members.test/vault/a.js"), "-");
        // A picture a script makes and puts into the page is one request.
        expect("the made picture was asked for", sites.asked("http://other.test/made.png"), "-");
        net::Url const place = *net::parse_url("http://members.test/members/one");
        if (!loader.sign_ins().ahead("", place))
            expect("before the cookies are cleared", "nothing is remembered", "something is");
        loader.clear_data(0, true, false);
        if (loader.sign_ins().ahead("", place))
            expect("after the cookies are cleared", "something is remembered", "nothing is");
        return passed;
    };
    if (only_threads)
        return run(true, true) ? 0 : 1;
    if (!run(false, false))
        return 1;
    std::cout << "again, each tab's page in an engine of its own:\n";
    if (!run(true, false))
        return 1;
    std::cout << "again, each page's engine on a thread of its own:\n";
    return run(true, true) ? 0 : 1;
}
