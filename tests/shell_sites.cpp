// The shell's dealings with single sites — what the address bar says of a
// connection, the menu under its dot, the site page (about:site), HTTPS
// everywhere and its warning, a certificate warning gone on past — driven
// by a --script file as the browser's own --script mode drives it, against
// sites this program serves itself: nothing here reaches a network.
//
//   shell_sites --script <file> --theme <themes/default.json> --certificates <tests/fixtures/x509> [--threads | --process] [--js-heap-limit MB] [--update-goldens]
//
// The sites, each serving the files of the script's folder by name:
//   https://sashfold.test/      over a connection whose facts are those of a
//                               TLS 1.3 handshake with the fixtures' leaf and
//                               intermediate certificates
//   http://plain.test/          over plain HTTP; https://plain.test/ cannot
//                               be connected to
//   http://localhost/           over plain HTTP: a machine of the reader's own
//   https://selfsigned.test/    refused for its certificate, until the reader
//                               has made an exception for it
//   https://other.test/         a second site over HTTPS, nothing known of its
//                               connection
//   https://strict.test/        cannot be connected to, and has asked to be
//                               reached over HTTPS only
// Each has a cookie jar for every container, kept by this program.
//
// As the browser's --script does, the script is run by a whole shell and
// then by one whose pages are in engines, and passes when both runs do.
// With --threads it is run once, each page's engine on a thread of its own:
// for what a page waits for, which it cannot do on the window's thread.
// With --process the same, and the web's pages are in their confined process.
#include "crypto/Sha2.h"
#include "net/Cookies.h"
#include "net/DataUrl.h"
#include "net/Url.h"
#include "net/tls/X509.h"
#include "platform/Clipboard.h"
#include "platform/FileChooser.h"
#include "platform/Tls.h"
#include "text/FontManager.h"
#include "ui/Browser.h"
#include "ui/Script.h"
#include "ui/Theme.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <vector>

using namespace sashfold;

namespace {

std::vector<std::uint8_t> read_file(std::filesystem::path const& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::string hex_of(std::span<std::uint8_t const> bytes)
{
    std::string out;
    for (std::uint8_t const byte : bytes) {
        out += "0123456789abcdef"[byte >> 4];
        out += "0123456789abcdef"[byte & 15];
    }
    return out;
}

std::int64_t now_seconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

class SiteLoader final : public ui::Loader {
public:
    SiteLoader(std::filesystem::path folder, std::filesystem::path const& certificates)
        : m_folder(std::move(folder))
    {
        // The connection to sashfold.test, as a handshake would have left it.
        platform::TlsFacts facts;
        facts.protocol = "TLS 1.3";
        facts.cipher_suite = "TLS_AES_128_GCM_SHA256";
        facts.application_protocol = "h2";
        for (char const* name : { "leaf.pem", "inter.pem" }) {
            for (tls::Certificate const& certificate : tls::parse_issuer_certificates(read_file(certificates / name)))
                facts.chain.push_back(certificate.der);
        }
        platform::note_tls_facts("sashfold.test", 443, std::move(facts));
        for (tls::Certificate const& certificate : tls::parse_issuer_certificates(read_file(certificates / "self.pem")))
            m_self_signed = hex_of(crypto::Sha256::hash(certificate.der));
    }

    net::FetchResult load(net::Url const& url, std::string const& referrer, bool, std::string_view) override { return serve(url, referrer); }
    net::FetchResult load_subresource(net::Url const& url, net::Url const&, std::string const&, net::ResourceKind, net::RequestGuard const&,
        std::string_view) override
    {
        return serve(url);
    }
    net::FetchResult submit(net::Url const& url, std::string const& referrer, ui::PostedForm const&, std::string_view) override { return serve(url, referrer); }
    bool requires_https(std::string_view host) const override { return host == "strict.test"; }

    std::string cookies_for(net::Url const& url, std::string_view container, net::Url const* first_party) override
    {
        return jar(container).cookie_header(url, first_party, now_seconds());
    }
    void set_cookie(net::Url const& url, std::string_view line, std::string_view container, net::Url const* first_party) override
    {
        jar(container).store(url, first_party, { net::Header { "Set-Cookie", std::string(line) } }, now_seconds());
    }
    std::vector<SiteCookie> site_cookies(std::string_view host, std::string_view container) override
    {
        std::vector<SiteCookie> out;
        for (net::Cookie const& cookie : jar(container).list()) {
            if (of_site(cookie, host))
                out.push_back({ cookie.name, cookie.domain, cookie.path, cookie.name.size() + cookie.value.size(), cookie.host_only, cookie.secure,
                    cookie.http_only, cookie.expires });
        }
        return out;
    }
    std::size_t remove_site_cookies(std::string_view host, std::string_view container, std::string_view name, std::string_view domain,
        std::string_view path) override
    {
        return jar(container).remove([&](net::Cookie const& cookie) {
            if (!of_site(cookie, host))
                return false;
            return name.empty() || (cookie.name == name && (domain.empty() || cookie.domain == domain) && (path.empty() || cookie.path == path));
        });
    }
    std::vector<std::string> cookie_containers() const override
    {
        std::vector<std::string> names { std::string() };
        std::lock_guard<std::mutex> const lock(m_mutex);
        for (auto const& [name, kept] : m_jars) {
            if (!name.empty() && name != ui::private_container_name)
                names.push_back(name);
        }
        return names;
    }
    void end_private_session() override { jar(ui::private_container_name).clear_since(0); }

private:
    static bool of_site(net::Cookie const& cookie, std::string_view host)
    {
        if (host.empty() || cookie.domain == host)
            return true;
        return !cookie.host_only && host.size() > cookie.domain.size() && host.ends_with(cookie.domain)
            && host[host.size() - cookie.domain.size() - 1] == '.';
    }

    net::CookieJar& jar(std::string_view container)
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return m_jars[std::string(container)];
    }

    net::FetchResult serve(net::Url const& url, std::string const& referrer = {})
    {
        if (url.scheme == "data") {
            // A page written into its own address, as the browser's loader serves one.
            std::optional<net::DataUrlPayload> payload = net::parse_data_url(url);
            if (!payload)
                return { std::nullopt, "not a data: URL" };
            net::FetchResponse response;
            response.status = 200;
            response.status_text = "OK";
            response.headers.push_back({ "Content-Type", payload->mime_type });
            response.body = std::move(payload->bytes);
            response.final_url = url;
            return { std::move(response), "" };
        }
        if (url.scheme == "file") {
            net::FetchResponse response;
            std::ifstream in(platform::path_of_file_uri(url.serialize()).value_or(""), std::ios::binary);
            if (!in)
                return { std::nullopt, "no such file" };
            response.status = 200;
            response.headers.push_back({ "Content-Type", "text/html; charset=utf-8" });
            response.body.assign(std::istreambuf_iterator<char>(in), {});
            response.final_url = url;
            return { std::move(response), "" };
        }
        bool const secure = url.scheme == "https";
        if (url.scheme != "http" && !secure)
            return { std::nullopt, "the test serves only its own sites" };
        if (secure && (url.host == "plain.test" || url.host == "strict.test"))
            return { std::nullopt, "could not connect to " + url.host + ":443" };
        if (secure && url.host == "selfsigned.test" && !platform::has_certificate_exception(url.host, m_self_signed))
            return { std::nullopt, "certificate validation failed: no chain to a trusted anchor [sha256 " + m_self_signed + "]" };
        bool const known = secure ? url.host == "sashfold.test" || url.host == "www.sashfold.test" || url.host == "other.test" || url.host == "selfsigned.test" : url.host == "plain.test" || url.host == "localhost";
        if (!known)
            return { std::nullopt, "could not resolve " + url.host };
        std::string name = url.serialize_path();
        while (!name.empty() && name.front() == '/')
            name.erase(name.begin());
        // /to?<address>: sent on there. /asked?<address>: how often it was asked for.
        if (std::optional<net::Url> const there = name == "to" ? net::parse_url(url.query.value_or("")) : std::nullopt) {
            net::FetchResult led = serve(*there, referrer);
            if (!led.response)
                led.failed_at = *there;
            return led;
        }
        if (name == "sent") {
            // What the request said sent it, and what the page says did, with the links there are to this page.
            net::FetchResponse response;
            response.status = 200;
            response.headers.push_back({ "Content-Type", "text/html; charset=utf-8" });
            if (url.query && url.query->starts_with("policy="))
                response.headers.push_back({ "Referrer-Policy", url.query->substr(7) });
            std::string const to = "https://other.test/sent";
            std::string const text = "<!doctype html><title>Sent</title><p>asked with [" + referrer + "]<p id=says></p>"
                "<p><a href=" + to + ">Plain</a> | <a rel=noreferrer href=" + to + ">Silent</a> | <a referrerpolicy=unsafe-url href=" + to + ">Whole</a> | <a href=/sent?home>Home</a></p>"
                "<form action=" + to + "><button>Form</button></form><script>says.textContent = 'told [' + document.referrer + ']';</script>";
            response.body.assign(text.begin(), text.end());
            response.final_url = url;
            return { std::move(response), "" };
        }
        if (name == "asked") {
            net::FetchResponse response;
            response.status = 200;
            response.headers.push_back({ "Content-Type", "text/html; charset=utf-8" });
            std::lock_guard<std::mutex> const lock(m_mutex);
            std::string const text = "<!doctype html><title>Asked</title><p>asked for " + std::to_string(m_asked[url.query.value_or("")]) + " times;";
            response.body.assign(text.begin(), text.end());
            response.final_url = url;
            return { std::move(response), "" };
        }
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            ++m_asked[url.serialize()];
        }
        if (name.empty() || name.find("..") != std::string::npos)
            return { std::nullopt, "not found" };
        std::ifstream file(m_folder / name, std::ios::binary);
        if (!file)
            return { std::nullopt, "not found" };
        net::FetchResponse response;
        response.status = 200;
        response.status_text = "OK";
        response.headers.push_back({ "Content-Type", "text/html; charset=utf-8" });
        // A page that no window of another site is to be tied to.
        if (url.query == "alone")
            response.headers.push_back({ "Cross-Origin-Opener-Policy", "same-origin" });
        response.body.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        response.final_url = url;
        return { std::move(response), "" };
    }

    std::filesystem::path m_folder;
    std::string m_self_signed;
    mutable std::mutex m_mutex;
    std::map<std::string, net::CookieJar> m_jars;
    std::map<std::string, int> m_asked;
};

}

int main(int argc, char** argv)
{
    std::size_t heap_limit_mb = 0; // none
    std::string script;
    std::string theme_path;
    std::string certificates;
    bool update = false;
    bool threads = false;
    bool process = false;
    for (int i = 1; i < argc; ++i) {
        std::string const arg = argv[i];
        if (arg == "--script" && i + 1 < argc)
            script = argv[++i];
        else if (arg == "--theme" && i + 1 < argc)
            theme_path = argv[++i];
        else if (arg == "--certificates" && i + 1 < argc)
            certificates = argv[++i];
        else if (arg == "--js-heap-limit" && i + 1 < argc)
            heap_limit_mb = std::strtoul(argv[++i], nullptr, 10);
        else if (arg == "--update-goldens")
            update = true;
        else if (arg == "--threads")
            threads = true;
        else if (arg == "--process")
            threads = process = true;
    }
    if (script.empty() || certificates.empty()) {
        std::cerr << "usage: shell_sites --script <file> --certificates <folder> [--theme <file>] [--threads | --process] [--js-heap-limit MB] [--update-goldens]\n";
        return 2;
    }
#ifdef __linux__
    if (process) {
        setenv("SASHFOLD_PAGE_PROCESS", "1", 1);
        setenv("SASHFOLD_PAGE_PROBE", "1", 1);
        if (!ui::Browser::split_off_pages({})) {
            std::cerr << "no process for the web's pages on this system\n";
            return 2;
        }
    }
#else
    if (process)
        return 2;
#endif
    // As the browser's --script: the built-in face alone, so the pictures
    // are the same on every machine; the process's own clipboard; and no
    // sound server to reach.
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
    auto const run = [&](bool in_engines, bool bless) {
        // (The exceptions a run made are the whole program's: the next run starts without them.)
        platform::remove_certificate_exceptions("selfsigned.test");
        SiteLoader loader(std::filesystem::absolute(std::filesystem::path(script)).parent_path(), certificates);
        ui::Browser browser(loader, theme, 1100, 1400);
        browser.set_js_heap_limit(heap_limit_mb * 1024u * 1024u);
        if (threads)
            browser.set_page_threads([] {});
        browser.set_pages_in_engines(in_engines);
        platform::write_clipboard_text({});
        ui::ScriptResult const result = ui::run_script(browser, script, bless, std::cout);
        return result.ok();
    };
    if (threads)
        return run(true, update) ? 0 : 1;
    if (!run(false, update))
        return 1;
    std::cout << "again, each tab's page in an engine of its own:\n";
    return run(true, false) ? 0 : 1;
}
