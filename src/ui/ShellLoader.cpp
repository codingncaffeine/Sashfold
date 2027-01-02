#include "ui/ShellLoader.h"

#include "ext/Api.h"
#include "ext/Requests.h"
#include "net/Proxy.h"

#include "ext/Resources.h"
#include "ui/PdfViewer.h"
#include "ui/UpdatePackage.h"

#include "core/Ascii.h"
#include "core/Timeline.h"
#include "core/TraceClock.h"
#include "net/Connections.h"
#include "net/Http.h"
#include "net/HttpAuth.h"
#include "net/RequestOwner.h"
#include "net/Stopper.h"
#include "platform/Net.h"
#include "platform/ReadFile.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string_view>
#include <vector>

namespace sashfold::ui {

std::string default_referrer(net::Url const* from, net::Url const& to)
{
    if (!from || (from->scheme != "http" && from->scheme != "https"))
        return {};
    if (from->scheme == "https" && to.scheme != "https")
        return {};
    if (from->serialize_origin() == to.serialize_origin()) {
        net::Url stripped = *from;
        stripped.fragment.reset();
        stripped.username.clear();
        stripped.password.clear();
        return stripped.serialize();
    }
    return from->serialize_origin() + "/";
}

namespace {

std::int64_t unix_seconds()
{
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

// The Accept a request carries when its caller set none, by what it is for
// (Fetch §4.1 "fetch", step 12): a server that answers one address with a
// picture or with a page to show it in decides by this. Only the image
// formats decoded here are named.
char const* default_accept(net::ResourceKind kind)
{
    switch (kind) {
    case net::ResourceKind::Document:
    case net::ResourceKind::Subdocument:
    case net::ResourceKind::Object:
        return "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8";
    case net::ResourceKind::Image:
        return "image/webp,image/png,image/svg+xml,image/*;q=0.8,*/*;q=0.5";
    case net::ResourceKind::Stylesheet:
        return "text/css,*/*;q=0.1";
    default:
        return "*/*";
    }
}

// The document a request is made for: the one its guard names, or the page.
net::Url const& client_of(net::RequestGuard const& guard, net::Url const& first_party)
{
    return guard.client && (guard.client->scheme == "http" || guard.client->scheme == "https") ? *guard.client : first_party;
}

// Fetch Metadata (the Sec-Fetch-* request headers every engine sends): what a
// request is for, how it was made, and how far its initiator is from where
// it goes — "none" when the reader asked for it. A server may refuse a
// request that claims a browser and says none of it.
std::string fetch_site(net::Url const* initiator, net::Url const& target)
{
    if (initiator == nullptr || (initiator->scheme != "http" && initiator->scheme != "https"))
        return "none";
    if (initiator->serialize_origin() == target.serialize_origin())
        return "same-origin";
    if (initiator->scheme == target.scheme
        && net::registrable_domain(initiator->serialize_host()) == net::registrable_domain(target.serialize_host()))
        return "same-site";
    return "cross-site";
}

char const* fetch_destination(net::ResourceKind kind)
{
    switch (kind) {
    case net::ResourceKind::Document: return "document";
    case net::ResourceKind::Subdocument: return "iframe";
    case net::ResourceKind::Object: return "object";
    case net::ResourceKind::Image: return "image";
    case net::ResourceKind::Script: return "script";
    case net::ResourceKind::Stylesheet: return "style";
    case net::ResourceKind::Font: return "font";
    case net::ResourceKind::Worker: return "worker";
    default: return "empty";
    }
}

// The mode a destination is fetched in: a document navigates, a font and
// what fetch() and XMLHttpRequest ask for go in cors mode, a worker's
// script same-origin, and a picture, a classic script or a stylesheet
// no-cors.
char const* fetch_mode(net::ResourceKind kind)
{
    switch (kind) {
    case net::ResourceKind::Document:
    case net::ResourceKind::Subdocument:
    case net::ResourceKind::Object:
        return "navigate";
    case net::ResourceKind::Font:
    case net::ResourceKind::Xhr:
        return "cors";
    case net::ResourceKind::Worker:
        return "same-origin";
    default:
        return "no-cors";
    }
}

void add_fetch_metadata(std::vector<net::Header>& headers, std::string_view destination, std::string_view mode,
    std::string const& site, bool navigation)
{
    auto const has = [&headers](std::string_view name) {
        return std::any_of(headers.begin(), headers.end(), [name](net::Header const& header) { return ascii_ci_equals(header.name, name); });
    };
    if (!has("sec-fetch-dest"))
        headers.push_back({ "Sec-Fetch-Dest", std::string(destination) });
    if (!has("sec-fetch-mode"))
        headers.push_back({ "Sec-Fetch-Mode", std::string(mode) });
    if (!has("sec-fetch-site"))
        headers.push_back({ "Sec-Fetch-Site", site });
    // Global Privacy Control, on every request the reader's pages make.
    if (net::global_privacy_control() && !has("sec-gpc"))
        headers.push_back({ "Sec-GPC", "1" });
    if (navigation) {
        // A navigation the reader made (Fetch Metadata §2.4); and the
        // wish every engine states before a navigation, that an http
        // address be sent on to its https one.
        if (!has("sec-fetch-user"))
            headers.push_back({ "Sec-Fetch-User", "?1" });
        if (!has("upgrade-insecure-requests"))
            headers.push_back({ "Upgrade-Insecure-Requests", "1" });
    }
}

// A page's requests on stderr under SASHFOLD_NET_TRACE=1: the method, the
// status or the error, the address and the size — what a stream that
// starts failing looks like from here.
bool net_tracing()
{
    static bool const wanted = [] {
        char const* const value = std::getenv("SASHFOLD_NET_TRACE");
        return value != nullptr && value[0] == '1';
    }();
    return wanted;
}

// SASHFOLD_NET_TRACE_DIR=<dir>: what each traced exchange sent and got
// back, kept as <n>.req and <n>.res beside its whole address in <n>.url,
// the trace line naming <n>. A protocol that fails inside its bodies
// (a token refused, a message the page answered wrongly) shows nothing
// in the line itself.
std::string const& trace_directory()
{
    static std::string const directory = [] {
        char const* const value = std::getenv("SASHFOLD_NET_TRACE_DIR");
        return std::string(value != nullptr ? value : "");
    }();
    return directory;
}

void keep_bytes(std::string const& path, std::vector<std::uint8_t> const& bytes)
{
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<char const*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

void trace_request(std::string const& method, net::Url const& url, std::vector<std::uint8_t> const& sent,
    net::FetchResult const& result)
{
    std::string const address = url.serialize();
    std::string const shown = address.size() > 200 ? address.substr(0, 200) + "…" : address;
    std::string label;
    if (!trace_directory().empty()) {
        static std::atomic<unsigned> count { 0 };
        unsigned const number = ++count;
        label = "#" + std::to_string(number) + " ";
        std::error_code ignored;
        std::filesystem::create_directories(trace_directory(), ignored);
        std::string const stem = trace_directory() + "/" + std::to_string(number);
        std::ofstream(stem + ".url", std::ios::binary) << method << ' ' << address << '\n';
        if (!sent.empty())
            keep_bytes(stem + ".req", sent);
        if (result.response)
            keep_bytes(stem + ".res", result.response->body);
        if (result.response) {
            // The headers sent, a cookie by its name alone: what the jar sent
            // matters here, not what it holds.
            std::ofstream header_file(stem + ".hdr", std::ios::binary);
            for (net::Header const& field : result.response->sent_headers) {
                if (field.name == "Cookie" || field.name == "cookie") {
                    header_file << "Cookie:";
                    std::string_view rest = field.value;
                    while (!rest.empty()) {
                        std::size_t const semicolon = rest.find(';');
                        std::string_view const pair = rest.substr(0, semicolon);
                        rest = semicolon == std::string_view::npos ? std::string_view {} : rest.substr(semicolon + 1);
                        std::string_view const name = pair.substr(0, pair.find('='));
                        header_file << ' ' << (name.starts_with(' ') ? name.substr(1) : name);
                    }
                    header_file << '\n';
                    continue;
                }
                header_file << field.name << ": " << field.value << '\n';
            }
        }
    }
    if (result.response) {
        std::cerr << "net: " << trace_stamp() << label << method << " " << result.response->status << " " << shown << " ("
                  << result.response->body.size() << " bytes" << (result.response->from_cache ? ", cached" : "") << ")\n";
        // A small answer from a media server is a message, not media: shown
        // whole, so what the server said can be read.
        if (address.find("videoplayback") != std::string::npos && result.response->body.size() <= 512) {
            std::string hex;
            for (std::uint8_t const byte : result.response->body) {
                hex += "0123456789abcdef"[byte >> 4];
                hex += "0123456789abcdef"[byte & 15];
            }
            std::cerr << "net: body " << hex << "\n";
        }
    } else
        std::cerr << "net: " << trace_stamp() << label << method << " failed " << shown << ": " << result.error << "\n";
}

}

namespace {

std::string percent_decode(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()
            && is_ascii_hex_digit(static_cast<unsigned char>(text[i + 1]))
            && is_ascii_hex_digit(static_cast<unsigned char>(text[i + 2]))) {
            unsigned const value = hex_digit_value(static_cast<unsigned char>(text[i + 1])) * 16u
                + hex_digit_value(static_cast<unsigned char>(text[i + 2]));
            out += static_cast<char>(value);
            i += 2;
        } else {
            out += text[i];
        }
    }
    return out;
}

std::string content_type_for(std::string const& path)
{
    std::size_t const dot = path.rfind('.');
    std::string extension = dot == std::string::npos ? "" : path.substr(dot + 1);
    for (char& c : extension)
        c = static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
    if (extension == "html" || extension == "htm")
        return "text/html; charset=utf-8";
    if (extension == "xhtml" || extension == "xht")
        return "application/xhtml+xml";
    if (extension == "xml")
        return "text/xml";
    if (extension == "txt" || extension == "md" || extension == "log" || extension == "text")
        return "text/plain; charset=utf-8";
    if (extension == "css")
        return "text/css; charset=utf-8";
    if (extension == "json")
        return "application/json";
    if (extension == "js")
        return "text/javascript";
    if (extension == "png")
        return "image/png";
    if (extension == "jpg" || extension == "jpeg")
        return "image/jpeg";
    if (extension == "gif")
        return "image/gif";
    if (extension == "webp")
        return "image/webp";
    if (extension == "bmp")
        return "image/bmp";
    if (extension == "ico")
        return "image/x-icon";
    if (extension == "svg")
        return "image/svg+xml";
    return "application/octet-stream";
}

net::FetchResult load_file(net::Url const& url)
{
    std::string path = percent_decode(url.serialize_path());
    // file:///C:/dir/page.html carries a leading slash the filesystem does not.
    if (path.size() >= 3 && path[0] == '/' && is_ascii_alpha(static_cast<unsigned char>(path[1]))
        && path[2] == ':')
        path.erase(0, 1);
    std::optional<std::string> const text = platform::read_file(path);
    if (!text)
        return { std::nullopt, "cannot read " + path };

    net::FetchResponse response;
    response.status = 200;
    response.status_text = "OK";
    response.headers.push_back({ "Content-Type", content_type_for(path) });
    response.body.assign(text->begin(), text->end());
    response.final_url = url;
    return { std::move(response), "" };
}

} // namespace

namespace {

// Mixed Content (W3C, §3 and §4): a page loaded over a secure connection — or
// from this machine — asks for nothing over an insecure one. Its pictures,
// sounds and videos are asked for over HTTPS instead ("upgradeable"); any
// other request is refused ("blockable"). A navigation is not judged.
bool host_is_local(net::Url const& url)
{
    std::string const& host = url.host;
    return host == "localhost" || host.ends_with(".localhost") || host.starts_with("127.") || host == "[::1]" || host == "::1";
}

bool secure_requester(net::Url const& url)
{
    return url.scheme == "https" || url.scheme == "wss" || ((url.scheme == "http" || url.scheme == "ws") && host_is_local(url));
}

bool insecure_target(net::Url const& url)
{
    return (url.scheme == "http" || url.scheme == "ws") && !host_is_local(url);
}

// The document the request is for: the frame's own, when the guard says.
// The page that had a document asked for: a tab's is known where the page
// keeps its address from the site, and a frame's by its referrer alone.
std::optional<net::Url> sender_of(std::string const& referrer, bool in_frame)
{
    std::string const sent_by = in_frame ? std::string() : net::current_request_owner().sent_by;
    std::optional<net::Url> from = net::parse_url(sent_by.empty() ? referrer : sent_by);
    if (from && from->scheme != "http" && from->scheme != "https")
        from.reset();
    return from;
}

net::Url const* requester_of(net::Url const* first_party, net::RequestGuard const& guard)
{
    return guard.client ? &*guard.client : first_party;
}

bool upgradeable(net::ResourceKind kind)
{
    return kind == net::ResourceKind::Image || kind == net::ResourceKind::Media;
}

// What a subresource request goes to: the policy's upgrade, then Mixed
// Content's for an upgradeable request from a secure page.
net::Url requested_url(net::Url const& requested, net::Url const* first_party, net::ResourceKind kind,
    net::RequestGuard const& guard)
{
    net::Url url = guard.upgrade_insecure ? net::upgraded_insecure(requested) : requested;
    net::Url const* const requester = requester_of(first_party, guard);
    if (requester && upgradeable(kind) && secure_requester(*requester) && insecure_target(url))
        url = net::upgraded_insecure(url);
    return url;
}

} // namespace

std::optional<std::string> ShellLoader::refusal(net::Url const& url, net::Url const* first_party,
    net::ResourceKind kind, net::RequestGuard const& guard, bool redirected)
{
    if (net::Url const* const requester = requester_of(first_party, guard);
        requester && kind != net::ResourceKind::Document && secure_requester(*requester) && insecure_target(url)
        && !upgradeable(kind)) {
        std::string const why = "mixed content: a secure page may not load " + url.serialize().substr(0, 200)
            + " over an insecure connection";
        if (net_tracing())
            std::cerr << "net: " << trace_stamp() << "refused " << url.serialize().substr(0, 200) << ": mixed content\n";
        return why;
    }
    if (!m_blocklists.empty()) {
        std::optional<net::Blocklists::Block> const block
            = m_blocklists.blocks(net::FilterRequest { &url, first_party, kind });
        if (block && (block->nefarious || m_filtering.load())) {
            ++m_blocked;
            if (first_party) {
                std::lock_guard<std::mutex> const lock(m_mutex);
                if (m_blocked_by_site.size() > 4096)
                    m_blocked_by_site.clear();
                ++m_blocked_by_site[first_party->host];
            }
            std::string const why = (block->nefarious ? "kept off by " : "blocked by ") + block->list + ": " + block->rule;
            if (net_tracing())
                std::cerr << "net: " << trace_stamp() << "refused " << url.serialize().substr(0, 200) << ": " << why << "\n";
            return why;
        }
    }
    if (guard.refusal)
        return guard.refusal(url, redirected);
    return std::nullopt;
}

std::function<std::optional<std::string>(net::Url&)> ShellLoader::hop_refusal(net::Url const* first_party,
    net::ResourceKind kind, net::RequestGuard const& guard)
{
    // The lists and the guard outlive the fetch they are asked during.
    return [this, first_party, kind, &guard](net::Url& next) -> std::optional<std::string> {
        next = requested_url(next, first_party, kind, guard);
        return refusal(next, first_party, kind, guard, true);
    };
}

std::shared_ptr<net::FetchTicket> ShellLoader::ask_plainly(net::Url const& url)
{
    return m_fetches.submit([this, url] {
        net::FetchOptions options;
        options.pool = &m_pool;
        options.transport_security = &m_transport_security;
        options.follow_redirects = false;
        options.receive_timeout_ms = 15000;
        options.max_body = 64u * 1024u;
        if (net_tracing())
            std::cerr << "net: " << trace_stamp() << "asked " << url.serialize().substr(0, 200) << "\n";
        return net::fetch(url, options);
    });
}

std::shared_ptr<net::FetchTicket> ShellLoader::fetch_release(std::string version, std::string running, std::string folder)
{
    return m_fetches.submit([this, version = std::move(version), running = std::move(running), folder = std::move(folder)] {
        auto const refused = [](std::string why) { return net::FetchResult(std::nullopt, std::move(why)); };
        std::string const archive_name = release_archive_name(version);
        if (archive_name.empty())
            return refused("this build has no download that replaces it");
        // SASHFOLD_RELEASES_FROM=<address>/: where the three files are
        // fetched from in place of the project's releases — for a test,
        // which is held to the release key like any other source.
        char const* const elsewhere = std::getenv("SASHFOLD_RELEASES_FROM");
        auto const get = [&](std::string const& name, std::size_t most) -> std::optional<std::vector<std::uint8_t>> {
            std::optional<net::Url> const url
                = net::parse_url(elsewhere != nullptr && *elsewhere ? std::string(elsewhere) + name : release_file_address(version, name));
            if (!url)
                return std::nullopt;
            net::FetchOptions options;
            options.pool = &m_pool;
            options.transport_security = &m_transport_security;
            options.receive_timeout_ms = 30000;
            options.max_body = most;
            if (net_tracing())
                std::cerr << "net: " << trace_stamp() << "release file " << url->serialize().substr(0, 200) << "\n";
            net::FetchResult result = net::fetch(*url, options);
            if (!result.response || result.response->status != 200)
                return std::nullopt;
            return std::move(result.response->body);
        };
        // The small ones first: without a list that is signed there is no
        // reason to fetch megabytes.
        std::optional<std::vector<std::uint8_t>> const checksums = get("SHA256SUMS", 1024u * 1024u);
        std::optional<std::vector<std::uint8_t>> const signature = checksums ? get("SHA256SUMS.sig", 1024u) : std::nullopt;
        if (!checksums || !signature)
            return refused("release " + version + " has no signed list of checksums to fetch");
        if (std::string why = release_refusal(version, running, *checksums, *signature, {}); why.find("not signed") != std::string::npos
            || why.find("not later") != std::string::npos)
            return refused(std::move(why));
        std::optional<std::vector<std::uint8_t>> const archive = get(archive_name, 256u * 1024u * 1024u);
        if (!archive)
            return refused(archive_name + " could not be fetched");
        if (std::string why = release_refusal(version, running, *checksums, *signature, *archive); !why.empty())
            return refused(std::move(why));
        std::string why;
        if (!stage_release(folder, version, *checksums, *signature, *archive, &why))
            return refused(std::move(why));
        net::FetchResponse kept;
        kept.status = 200;
        return net::FetchResult(std::move(kept), {});
    });
}

void ShellLoader::set_extensions(std::shared_ptr<ext::Store> extensions)
{
    m_extensions = std::move(extensions);
    if (!m_extensions)
        return;
    watch_cookies(m_cookies, {});
    m_extensions->set_cookie_jars([this](bool private_tabs, std::string_view container) {
        return &cookies(private_tabs ? private_container_name : container);
    });
    // A proxy that asks to be signed in to, with nothing known to sign in
    // with, is the extensions' to answer (webRequest.onAuthRequired): asked
    // on the thread of the fetch, which waits for them as it waits for any
    // listener that may answer. (The network's settings are the whole
    // program's; so is who it asks.)
    net::set_proxy_auth_ask([this, store = std::weak_ptr<ext::Store>(m_extensions)](net::ProxyChallenge const& challenge)
                                -> std::optional<net::ProxyCredentials> {
        std::shared_ptr<ext::Store> const kept = store.lock();
        std::optional<net::Url> const url = net::parse_url(challenge.url);
        if (!kept || !url)
            return std::nullopt;
        ext::Requests::SignInSay say
            = kept->requests().auth_required(*url, challenge.scheme, challenge.realm, challenge.proxy.host, challenge.proxy.port);
        if (say.given)
            return net::ProxyCredentials { std::move(say.given->username), std::move(say.given->password) };
        // (Basic is all a proxy is answered in.)
        net::RequestOwner const owner = net::current_request_owner();
        if (say.called_off || owner.tab < 0 || challenge.scheme != "basic")
            return std::nullopt;
        SignInAsked asked;
        asked.tab = owner.tab;
        asked.site = challenge.proxy.host + ":" + std::to_string(challenge.proxy.port);
        asked.realm = net::readable_realm(challenge.realm);
        asked.refused = challenge.failed_before;
        asked.in_the_clear = challenge.proxy.kind != net::ProxyServer::Kind::Https;
        asked.proxy = true;
        std::optional<net::ProxyCredentials> const refused = challenge.failed_before ? net::proxy_credentials(challenge.proxy) : std::nullopt;
        std::optional<net::Credentials> given = ask_reader_to_sign_in(std::move(asked), "proxy " + challenge.proxy.key(),
            [&]() -> std::optional<net::Credentials> {
                std::optional<net::ProxyCredentials> now = net::proxy_credentials(challenge.proxy);
                if (!now || !challenge.proxy.username.empty() || (refused && refused->username == now->username && refused->password == now->password))
                    return std::nullopt;
                return net::Credentials { std::move(now->username), std::move(now->password) };
            });
        if (!given)
            return std::nullopt;
        return net::ProxyCredentials { std::move(given->username), std::move(given->password) };
    });
}

net::SignIns& ShellLoader::sign_ins(std::string_view container)
{
    // (As a jar, it stays where it is once made.)
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_sign_ins[std::string(container)];
}

void ShellLoader::set_sign_in_ask(SignInAsk ask)
{
    std::lock_guard<std::mutex> const lock(m_sign_in_mutex);
    m_sign_in_ask = std::move(ask);
}

void ShellLoader::forget_declined(std::int64_t tab)
{
    std::lock_guard<std::mutex> const lock(m_sign_in_mutex);
    std::erase_if(m_declined, [tab](auto const& declined) { return declined.first == tab; });
}

std::optional<net::Credentials> ShellLoader::ask_reader_to_sign_in(SignInAsked asked, std::string const& key,
    std::function<std::optional<net::Credentials>()> const& known)
{
    std::pair<std::int64_t, std::string> const place(asked.tab, key);
    // (Stop ends the question as it ends the request, and so does the page's going.)
    net::Stopper::Cut const cut(net::current_request_owner().stop, [] {});
    std::shared_ptr<SignInWait> mine;
    SignInAsk ask;
    std::optional<net::FetchPool::Aside> aside; // (ends with no lock held)
    {
        std::unique_lock<std::mutex> lock(m_sign_in_mutex);
        if (!m_sign_in_ask || m_declined.contains(place))
            return std::nullopt;
        if (auto const under_way = m_signing_in.find(place); under_way != m_signing_in.end()) {
            std::shared_ptr<SignInWait> const theirs = under_way->second;
            aside.emplace();
            while (!theirs->done && !cut.done())
                m_signed_in.wait_for(lock, std::chrono::milliseconds(20));
            return theirs->answer;
        }
        mine = std::make_shared<SignInWait>();
        m_signing_in.emplace(place, mine);
        ask = m_sign_in_ask;
    }
    aside.emplace();
    std::optional<net::Credentials> elsewhere;
    asked.ended = [&] {
        elsewhere = known();
        return cut.done() || elsewhere.has_value();
    };
    std::optional<net::Credentials> answer = ask(asked);
    bool const declined = !answer && !elsewhere && !cut.done();
    if (!answer)
        answer = std::move(elsewhere);
    {
        std::lock_guard<std::mutex> const lock(m_sign_in_mutex);
        mine->done = true;
        mine->answer = answer;
        m_signing_in.erase(place);
        if (declined)
            m_declined.insert(place);
    }
    m_signed_in.notify_all();
    return answer;
}

void ShellLoader::watch_cookies(net::CookieJar& jar, std::string_view container)
{
    if (!m_extensions)
        return;
    bool const private_tabs = container == private_container_name;
    jar.watch([store = std::weak_ptr<ext::Store>(m_extensions), private_tabs, named = private_tabs ? std::string() : std::string(container)](net::CookieChange const& change) {
        if (std::shared_ptr<ext::Store> const kept = store.lock())
            ext::tell_cookie_changed(*kept, private_tabs, named, change);
    });
}

net::CookieJar& ShellLoader::cookies(std::string_view container)
{
    if (container.empty())
        return m_cookies;
    // A jar, once made, stays where it is: only the finding of it is locked.
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const [place, made] = m_container_jars.try_emplace(std::string(container));
    if (made)
        watch_cookies(place->second, container);
    return place->second;
}

net::FetchResult ShellLoader::submit(net::Url const& url, std::string const& referrer, PostedForm const& form,
    std::string_view container)
{
    // (A navigation is its own first party.)
    return post_form(url, nullptr, referrer, form, net::ResourceKind::Document, {}, container);
}

net::FetchResult ShellLoader::submit_in_frame(net::Url const& url, net::Url const& first_party, std::string const& referrer,
    PostedForm const& form, net::ResourceKind kind, net::RequestGuard const& guard, std::string_view container)
{
    return post_form(url, &first_party, referrer, form, kind, guard, container);
}

net::FetchResult ShellLoader::post_form(net::Url const& url, net::Url const* first_party, std::string const& referrer,
    PostedForm const& form, net::ResourceKind kind, net::RequestGuard const& guard, std::string_view container)
{
    if (std::optional<std::string> refused = refusal(url, first_party, kind, guard, false))
        return { std::nullopt, std::move(*refused) };
    // (A page of an extension's is shown as it is asked for: nothing reads
    // what the form sends but an extension that listens to requests.)
    if (ext::is_extension_scheme(url.scheme)) {
        std::string const address = first_party ? first_party->serialize() : net::current_request_owner().sent_by;
        std::optional<net::Url> const from = address.empty() ? std::nullopt : net::parse_url(address);
        std::vector<net::Header> const said { net::Header { "Content-Type", form.content_type } };
        return load_extension_told(url, from ? &*from : nullptr, first_party, guard, kind, "POST", container, &said, &form.body);
    }
    if (url.scheme != "http" && url.scheme != "https")
        return { std::nullopt, "a form can be posted to a web address only" };
    net::FetchOptions options;
    options.cookie_jar = &cookies(container);
    options.first_party = first_party;
    options.referrer = referrer;
    options.cache = nullptr; // what a POST brings back is never the cache's
    options.pool = &m_pool;
    options.transport_security = &m_transport_security;
    options.method = "POST";
    options.headers.push_back({ "Content-Type", form.content_type });
    options.headers.push_back({ "Origin", form.origin.empty() ? std::string("null") : form.origin });
    std::optional<net::Url> const initiator = sender_of(referrer, first_party != nullptr);
    add_fetch_metadata(options.headers, first_party ? "iframe" : "document", "navigate", fetch_site(initiator ? &*initiator : nullptr, url), true);
    options.body = form.body;
    options.hop_refusal = hop_refusal(first_party, kind, guard);
    return noted(kind, judged_fetch(url, options, first_party, guard, kind, container));
}

std::shared_ptr<net::FetchTicket> ShellLoader::submit_ahead(net::Url const& url, std::string const& referrer,
    PostedForm const& form, std::string_view container)
{
    if (url.scheme != "http" && url.scheme != "https")
        return nullptr;
    return m_fetches.submit([this, url, referrer, form, held = std::string(container)] {
        return submit(url, referrer, form, held);
    });
}

std::vector<std::string> ShellLoader::container_names() const
{
    // (The private tabs' jar is no container of the reader's: it has no
    // file, and is not listed.)
    std::vector<std::string> names;
    std::lock_guard<std::mutex> const lock(m_mutex);
    for (auto const& [name, jar] : m_container_jars) {
        if (name != private_container_name)
            names.push_back(name);
    }
    return names;
}

net::FetchResult ShellLoader::load_extension(net::Url const& url, net::Url const* requester) const
{
    if (!m_extensions)
        return { std::nullopt, "no extension is installed at that address" };
    std::string refusal;
    std::optional<ext::Resource> resource = ext::serve(*m_extensions, url, requester, &refusal);
    if (!resource)
        return { std::nullopt, std::move(refusal) };
    net::FetchResponse response;
    response.status = 200;
    response.status_text = "OK";
    response.headers.push_back({ "Content-Type", std::move(resource->content_type) });
    if (!resource->policy.empty())
        response.headers.push_back({ "Content-Security-Policy", std::move(resource->policy) });
    // Its pages may read its files from scripts (fetch, XMLHttpRequest).
    // A page of the web is handed only what the manifest lets every page
    // have (ext::serve), and that any script there may read, as both
    // browsers have it: an extension's own script in the page fetches its
    // files and imports its modules so.
    if (requester && ext::is_extension_scheme(requester->scheme))
        response.headers.push_back({ "Access-Control-Allow-Origin", requester->serialize_origin() });
    else
        response.headers.push_back({ "Access-Control-Allow-Origin", "*" });
    response.body = std::move(resource->body);
    response.final_url = url;
    return { std::move(response), "" };
}

net::FetchResult ShellLoader::load_extension_by_worker(net::Url const& url, net::Url const* requester, net::ResourceKind kind,
    std::string_view method, std::vector<net::Header> const* headers, std::vector<std::uint8_t> const* body) const
{
    // (What the worker itself asks for is never put to it.)
    std::string const worker = "/" + std::string(ext::generated_background_page);
    bool const own = !requester || (requester->scheme == url.scheme && requester->host == url.host && requester->serialize_path() != worker);
    // (A form may be sent to a page of the package's; a script's request with
    // anything but GET is the worker's alone to answer.)
    auto const of_the_package = [&]() -> net::FetchResult {
        if (kind == net::ResourceKind::Xhr && method != "GET" && method != "HEAD")
            return { std::nullopt, "an extension's file takes no " + std::string(method) };
        return load_extension(url, requester);
    };
    if (!m_extensions || !own || url.serialize_path() == worker)
        return of_the_package();
    auto const destination = [&]() -> std::string_view {
        switch (kind) {
        case net::ResourceKind::Document:
            return "document";
        case net::ResourceKind::Subdocument:
            return "iframe";
        case net::ResourceKind::Object:
            return "object";
        case net::ResourceKind::Stylesheet:
            return "style";
        case net::ResourceKind::Script:
            return "script";
        case net::ResourceKind::Worker:
            return "worker";
        case net::ResourceKind::Image:
            return "image";
        case net::ResourceKind::Font:
            return "font";
        default:
            return "";
        }
    };
    std::optional<ext::Requests::WorkerResponse> answer = m_extensions->requests().ask_worker({ &url, method, destination(), headers, body });
    if (!answer)
        return of_the_package();
    if (answer->failed)
        return { std::nullopt, "the extension's service worker answered with an error" };
    if (answer->status >= 300 && answer->status < 400) {
        for (net::Header const& header : answer->headers) {
            if (!ascii_ci_equals(header.name, "location"))
                continue;
            // (To the extension's own files alone: nothing here goes to the network.)
            std::optional<net::Url> const to = net::parse_url(header.value, &url);
            if (to && to->scheme == url.scheme && to->host == url.host)
                return load_extension(*to, requester);
            return { std::nullopt, "the extension's service worker sent the request elsewhere" };
        }
    }
    net::FetchResponse response;
    response.status = answer->status;
    response.status_text = std::move(answer->status_text);
    response.headers = std::move(answer->headers);
    // A page it makes is held to the policy the extension's pages are.
    if (kind == net::ResourceKind::Document || kind == net::ResourceKind::Subdocument || kind == net::ResourceKind::Object) {
        std::optional<ext::Installed> const entry = m_extensions->find_host(url.host);
        std::shared_ptr<ext::Loaded const> const loaded = entry ? m_extensions->open(entry->id) : nullptr;
        if (!loaded)
            return { std::nullopt, "no extension is installed at that address" };
        response.headers.push_back({ "Content-Security-Policy", loaded->manifest.effective_pages_policy() });
    }
    response.body = std::move(answer->body);
    response.final_url = url;
    return { std::move(response), "" };
}

net::FetchResult ShellLoader::load(net::Url const& url, std::string const& referrer,
    bool bypass_cache, std::string_view container)
{
    return load_document(url, referrer, bypass_cache, container, nullptr);
}

std::size_t ShellLoader::blocked_requests_for(std::string_view host) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = m_blocked_by_site.find(host);
    return found == m_blocked_by_site.end() ? 0 : found->second;
}

namespace {

// Whether a cookie is one a site's pages are sent: set for its host, or by
// a domain above it for its subdomains. Every cookie, for no host.
bool cookie_of_site(net::Cookie const& cookie, std::string_view host)
{
    if (host.empty() || cookie.domain == host)
        return true;
    return !cookie.host_only && host.size() > cookie.domain.size() && host.ends_with(cookie.domain)
        && host[host.size() - cookie.domain.size() - 1] == '.';
}

}

std::vector<Loader::SiteCookie> ShellLoader::site_cookies(std::string_view host, std::string_view container)
{
    std::vector<SiteCookie> out;
    for (net::Cookie const& cookie : cookies(container).list()) {
        if (!cookie_of_site(cookie, host))
            continue;
        out.push_back({ cookie.name, cookie.domain, cookie.path, cookie.name.size() + cookie.value.size(), cookie.host_only, cookie.secure,
            cookie.http_only, cookie.expires });
    }
    return out;
}

std::size_t ShellLoader::remove_site_cookies(std::string_view host, std::string_view container, std::string_view name,
    std::string_view domain, std::string_view path)
{
    if (host.empty())
        sign_ins(container).clear_since(0);
    else if (name.empty())
        sign_ins(container).clear_host(host);
    return cookies(container).remove([&](net::Cookie const& cookie) {
        if (!cookie_of_site(cookie, host))
            return false;
        if (name.empty())
            return true;
        return cookie.name == name && (domain.empty() || cookie.domain == domain) && (path.empty() || cookie.path == path);
    });
}

std::vector<std::string> ShellLoader::cookie_containers() const
{
    std::vector<std::string> names { std::string() };
    for (std::string& name : container_names())
        names.push_back(std::move(name));
    return names;
}

void ShellLoader::end_private_session()
{
    // (The jar stays where it is — a fetch on its way may hold it — and is emptied.)
    cookies(private_container_name).clear_since(0);
    sign_ins(private_container_name).clear_since(0);
    m_private_cache.clear_since(0);
}

Loader::Cleared ShellLoader::clear_data(std::int64_t since, bool cookies, bool cache)
{
    Cleared gone;
    if (cookies) {
        gone.cookies += m_cookies.clear_since(since);
        for (std::string const& name : container_names())
            gone.cookies += this->cookies(name).clear_since(since);
        // What was signed in with keeps the reader signed in as a cookie
        // does, and goes with them.
        std::lock_guard<std::mutex> const lock(m_mutex);
        for (auto& [name, kept] : m_sign_ins)
            kept.clear_since(since);
    }
    if (cache)
        gone.cached = m_cache.clear_since(since);
    return gone;
}

net::FetchResult ShellLoader::load_document(net::Url const& url, std::string const& referrer,
    bool bypass_cache, std::string_view container, std::shared_ptr<net::BodyTap> const& tap, std::shared_ptr<net::BodySink> const& sink,
    std::vector<net::Header> const* download_headers)
{
    net::RequestGuard const none;
    if (std::optional<std::string> refused = refusal(url, nullptr, net::ResourceKind::Document, none, false))
        return { std::nullopt, std::move(*refused) };
    if (url.scheme == "file")
        return load_file(url);
    if (ext::is_extension_scheme(url.scheme)) {
        // The reader's own navigation reads any page of an extension; one a
        // page of the web sent the tab on reads only what is offered to it.
        std::string const sent_by = net::current_request_owner().sent_by;
        std::string const& address = sent_by.empty() ? referrer : sent_by;
        std::optional<net::Url> const from = address.empty() ? std::nullopt : net::parse_url(address);
        bool const sent = from && (from->scheme == "http" || from->scheme == "https" || ext::is_extension_scheme(from->scheme));
        return load_extension_told(url, sent ? &*from : nullptr, nullptr, none, net::ResourceKind::Document, "GET", container);
    }
    net::FetchOptions options;
    options.cookie_jar = &cookies(container);
    options.first_party = nullptr; // a navigation is its own first party
    options.referrer = referrer;
    options.cache = bypass_cache ? nullptr : &cache_for(container);
    options.pool = &m_pool;
    options.transport_security = &m_transport_security;
    // A navigation redirected onto a listed site is refused where it lands.
    options.hop_refusal = hop_refusal(nullptr, net::ResourceKind::Document, none);
    options.tap = tap;
    options.sink = sink;
    if (download_headers) {
        // A download of the manager's own asking: the file as the server
        // stores it, so that a range of it is a range of the file; and a
        // server that goes silent is given up on, to be asked again.
        options.identity = true;
        options.receive_timeout_ms = 30000;
        options.headers = *download_headers;
    }
    std::optional<net::Url> const initiator = sender_of(referrer, false);
    add_fetch_metadata(options.headers, "document", "navigate", fetch_site(initiator ? &*initiator : nullptr, url), true);
    net::FetchResult result = noted(net::ResourceKind::Document, judged_fetch(url, options, nullptr, none, net::ResourceKind::Document, container));
    if (net_tracing())
        trace_request("GET", url, options.body, result);
    return result;
}

void ShellLoader::Census::Kind::add(Kind const& more)
{
    fetches += more.fetches;
    cached += more.cached;
    failed += more.failed;
    timing.add(more.timing);
    waited_ms += more.waited_ms;
}

ShellLoader::Census::Kind& ShellLoader::Census::of(net::ResourceKind kind)
{
    switch (kind) {
    case net::ResourceKind::Document:
        return document;
    case net::ResourceKind::Subdocument:
    case net::ResourceKind::Object:
        return subdocument;
    case net::ResourceKind::Stylesheet:
        return stylesheet;
    case net::ResourceKind::Script:
    case net::ResourceKind::Worker:
        return script;
    case net::ResourceKind::Image:
        return image;
    case net::ResourceKind::Font:
        return font;
    case net::ResourceKind::Xhr:
    case net::ResourceKind::Ping:
        return xhr;
    case net::ResourceKind::Media:
    case net::ResourceKind::Other:
        break;
    }
    return other;
}

ShellLoader::Census::Kind const& ShellLoader::Census::of(net::ResourceKind kind) const
{
    return const_cast<Census&>(*this).of(kind);
}

ShellLoader::Census::Kind ShellLoader::Census::total() const
{
    Kind sum;
    for (Kind const* kind : { &document, &subdocument, &stylesheet, &script, &image, &font, &xhr, &other })
        sum.add(*kind);
    return sum;
}

net::FetchResult ShellLoader::noted(net::ResourceKind kind, net::FetchResult result)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    Census::Kind& entry = m_census.of(kind);
    ++entry.fetches;
    if (!result.response)
        ++entry.failed;
    else if (result.response->from_cache)
        ++entry.cached;
    entry.timing.add(result.timing);
    return result;
}

struct ShellLoader::ExtensionWatch {
    std::shared_ptr<ext::RequestPass> pass; // of the hop in flight
    std::optional<net::Url> initiator;
    std::optional<net::Url> top;
    ext::RequestType type = ext::RequestType::Other;
    std::string method;
    std::int64_t tab = -1;
    std::int64_t frame = 0;
    std::int64_t parent_frame = -1;
    std::uint64_t flow = 0; // the sign-in the page that asks is for
    bool private_tab = false;
    std::uint64_t request = 0; // the number its events carry, the same through every redirect
    bool opaque = false; // the initiator's origin is no one's
    std::string document;
    std::string parent_document;
    bool preflight = false;
    bool synchronous = false;
    // What is sent, held by whoever asks for as long as the request lasts.
    std::vector<std::uint8_t> const* body = nullptr;
    std::string content_type;
    int status = 0; // of the last response, for what a redirect makes of the request
    bool sent_on = false; // an extension, and no server, named the address it goes to next
    int turns = 0; // how often one did
    // An extension sent the request to an address that is not of the web
    // (a file of its own): the fetch ends, and this is what is read.
    std::optional<net::Url> elsewhere;
};

namespace {

ext::RequestType request_type_of(net::ResourceKind kind)
{
    switch (kind) {
    case net::ResourceKind::Document:
        return ext::RequestType::MainFrame;
    case net::ResourceKind::Subdocument:
        return ext::RequestType::SubFrame;
    case net::ResourceKind::Script:
    case net::ResourceKind::Worker:
        return ext::RequestType::Script;
    case net::ResourceKind::Stylesheet:
        return ext::RequestType::Stylesheet;
    case net::ResourceKind::Image:
        return ext::RequestType::Image;
    case net::ResourceKind::Font:
        return ext::RequestType::Font;
    case net::ResourceKind::Xhr:
        return ext::RequestType::Xhr;
    case net::ResourceKind::Media:
        return ext::RequestType::Media;
    case net::ResourceKind::Object:
        return ext::RequestType::Object;
    case net::ResourceKind::Ping:
        return ext::RequestType::Ping;
    case net::ResourceKind::Other:
        break;
    }
    return ext::RequestType::Other;
}

bool of_the_web(net::Url const& url)
{
    return url.scheme == "http" || url.scheme == "https";
}

}

std::shared_ptr<ShellLoader::ExtensionWatch> ShellLoader::extension_watch(net::Url const* first_party, net::RequestGuard const& guard,
    net::ResourceKind kind, std::string_view method, std::string_view container, std::vector<net::Header> const* headers,
    std::vector<std::uint8_t> const* body)
{
    if (!m_extensions || !m_extensions->requests().active())
        return nullptr;
    net::RequestOwner const owner = net::current_request_owner();
    auto watch = std::make_shared<ExtensionWatch>();
    if (first_party)
        watch->top = *first_party;
    if (net::Url const* const requester = requester_of(first_party, guard))
        watch->initiator = *requester;
    watch->opaque = guard.client_opaque || owner.sent_by_opaque;
    if (kind == net::ResourceKind::Document && !owner.sent_by.empty()) {
        watch->initiator = net::parse_url(owner.sent_by);
        watch->opaque = owner.sent_by_opaque;
    }
    watch->type = request_type_of(kind);
    watch->method = method.empty() ? std::string("GET") : std::string(method);
    watch->tab = owner.tab;
    watch->frame = owner.frame;
    watch->parent_frame = owner.parent_frame;
    watch->flow = owner.flow;
    watch->document = owner.document;
    watch->parent_document = owner.parent_document;
    if (headers) {
        // (A script cannot send this header: only the question asked ahead
        // of its request has it.)
        watch->preflight = watch->method == "OPTIONS" && net::find_header(*headers, "access-control-request-method") != nullptr;
        if (std::string const* const type = net::find_header(*headers, "content-type"))
            watch->content_type = *type;
    }
    watch->body = body;
    watch->private_tab = container == private_container_name;
    return watch;
}

std::optional<std::string> ShellLoader::extension_say(ExtensionWatch& watch, net::Url& url)
{
    // An extension may send a request on, and another send it on again, or
    // the same one back: as often as a server may.
    while (true) {
        ext::RequestInfo info;
        info.url = &url;
        info.initiator = watch.initiator ? &*watch.initiator : nullptr;
        info.top = watch.top ? &*watch.top : nullptr;
        info.type = watch.type;
        info.method = watch.method;
        info.tab = watch.tab;
        info.private_tab = watch.private_tab;
        info.request = watch.request;
        info.frame = watch.frame;
        info.parent_frame = watch.parent_frame;
        info.flow = watch.flow;
        info.opaque = watch.opaque;
        info.document = watch.document;
        info.parent_document = watch.parent_document;
        info.preflight = watch.preflight;
        info.synchronous = watch.synchronous;
        info.body = watch.body;
        info.content_type = watch.content_type;
        ext::RequestVerdict verdict = m_extensions->requests().before_request(info);
        watch.pass = std::move(verdict.pass);
        if (watch.pass)
            watch.request = watch.pass->id;
        if (verdict.kind == ext::RequestVerdict::Kind::Block) {
            std::string const why = "blocked by an extension: " + verdict.by;
            if (timeline_on())
                timeline("tab " + std::to_string(info.tab) + " frame " + std::to_string(info.frame), "request refused by " + verdict.by + ": " + timeline_text(url.serialize(), 200));
            if (net_tracing())
                std::cerr << "net: " << trace_stamp() << "refused " << url.serialize().substr(0, 200) << ": " << why << "\n";
            return why;
        }
        if (verdict.kind != ext::RequestVerdict::Kind::Redirect || !verdict.redirect)
            return std::nullopt;
        // (The question asked ahead of a request is answered where it was
        // asked, or the request does not go.)
        if (watch.preflight) {
            std::string const why = "the question asked ahead of a request may not be sent elsewhere";
            if (std::shared_ptr<ext::RequestPass> const last = std::move(watch.pass))
                m_extensions->requests().finished(*last, url, 0, false, why);
            return why;
        }
        if (net_tracing())
            std::cerr << "net: " << trace_stamp() << "sent on by an extension (" << verdict.by << "): " << url.serialize().substr(0, 200) << " -> "
                      << verdict.redirect->serialize().substr(0, 200) << "\n";
        if (timeline_on())
            timeline("tab " + std::to_string(info.tab) + " frame " + std::to_string(info.frame),
                "request sent elsewhere by " + verdict.by + ": " + timeline_text(url.serialize(), 200) + " -> " + timeline_text(verdict.redirect->serialize(), 200));
        url = std::move(*verdict.redirect);
        watch.sent_on = true;
        if (++watch.turns > 20) {
            if (std::shared_ptr<ext::RequestPass> const last = std::move(watch.pass))
                m_extensions->requests().finished(*last, url, 0, false, "too many redirects");
            return "too many redirects";
        }
        // (Nobody has a say on what is neither of the web nor a file of an
        // extension's.)
        if (!of_the_web(url) && url.scheme != "ws" && url.scheme != "wss" && !ext::is_extension_scheme(url.scheme)) {
            watch.pass.reset();
            return std::nullopt;
        }
    }
}

net::FetchResult ShellLoader::load_extension_told(net::Url const& url, net::Url const* requester, net::Url const* first_party,
    net::RequestGuard const& guard, net::ResourceKind kind, std::string_view method, std::string_view container,
    std::vector<net::Header> const* headers, std::vector<std::uint8_t> const* body)
{
    std::shared_ptr<ExtensionWatch> const watch = extension_watch(first_party, guard, kind, method, container, headers, body);
    if (!watch)
        return load_extension_by_worker(url, requester, kind, method, headers, body);
    net::Url at = url;
    if (std::optional<std::string> refused = extension_say(*watch, at))
        return { std::nullopt, std::move(*refused) };
    if (watch->sent_on && !ext::is_extension_scheme(at.scheme)) {
        if (at.scheme == "data" || at.scheme == "about")
            return net::fetch(at, net::FetchOptions {});
        return { std::nullopt, "an extension sent the request for its file to " + at.serialize().substr(0, 200) };
    }
    net::FetchResult result = load_extension_by_worker(at, requester, kind, method, headers, body);
    if (watch->pass)
        m_extensions->requests().served(*watch->pass, at, result.response ? &result.response->headers : nullptr);
    return result;
}

std::shared_ptr<net::SignInWays const> ShellLoader::sign_in_ways(net::Url const* first_party, net::RequestGuard const& guard,
    net::ResourceKind kind, std::string_view container, std::shared_ptr<ExtensionWatch> watch, bool reader)
{
    auto ways = std::make_shared<net::SignInWays>();
    ways->kept = &sign_ins(container);
    if (first_party)
        ways->page_site = net::registrable_domain(first_party->host);
    net::Url const* const requester = requester_of(first_party, guard);
    bool const anywhere = kind == net::ResourceKind::Document || kind == net::ResourceKind::Subdocument;
    ways->ask = [this, watch = std::move(watch), kept = ways->kept, page_site = ways->page_site, anywhere,
                    own = requester && !guard.client_opaque ? requester->serialize_origin() : std::string(), tab = net::current_request_owner().tab,
                    reader = reader && kind != net::ResourceKind::Ping, held = std::string(container)](net::SignInQuestion const& question) {
        net::SignInAnswer answer;
        if (watch && watch->pass) {
            // (The one that answers may have a request of its own to make first.)
            net::FetchPool::Aside const aside;
            ext::Requests::SignInSay say = m_extensions->requests().auth_required(*watch->pass, question.url, question.challenge, question.head);
            answer.refusal = std::move(say.refusal);
            if (say.given)
                answer.credentials = net::Credentials { std::move(say.given->username), std::move(say.given->password) };
            if (say.called_off || say.given)
                return answer;
        }
        std::string const origin = question.url.serialize_origin();
        if (!reader || tab < 0 || (!anywhere && origin != own))
            return answer;
        std::string const within = page_site == net::registrable_domain(question.url.host) ? std::string() : page_site;
        SignInAsked asked;
        asked.tab = tab;
        asked.site = origin.substr(question.url.scheme.size() + 3);
        asked.realm = net::readable_realm(question.challenge.realm());
        asked.refused = question.refused.has_value();
        asked.username = question.refused ? question.refused->username : std::string();
        asked.in_the_clear = question.url.scheme != "https" && question.challenge.scheme == "basic";
        answer.credentials = ask_reader_to_sign_in(std::move(asked), held + '\n' + within + '\n' + origin + '\n' + question.challenge.realm(),
            [&]() -> std::optional<net::Credentials> {
                std::optional<net::SignIns::Kept> now = kept->known(within, question.url, question.challenge);
                return now && now->credentials != question.refused ? std::optional(std::move(now->credentials)) : std::nullopt;
            });
        return answer;
    };
    return ways;
}

net::FetchResult ShellLoader::judged_fetch(net::Url const& asked, net::FetchOptions& options, net::Url const* first_party,
    net::RequestGuard const& guard, net::ResourceKind kind, std::string_view container, ScriptAsks const& script)
{
    if (kind == net::ResourceKind::Document)
        forget_declined(net::current_request_owner().tab);
    options.stop = script.outlives_page ? nullptr : net::current_request_owner().stop;
    if (options.stop && options.stop->stopped())
        return { std::nullopt, net::aborted };
    if (!m_extensions) {
        if (script.first) {
            if (std::optional<std::string> refused = script.first(asked))
                return { std::nullopt, std::move(*refused) };
        }
        if (options.cookie_jar)
            options.sign_in = sign_in_ways(first_party, guard, kind, container, nullptr);
        return net::fetch(asked, options);
    }
    // (With no extension that has a say, a server may still send the request
    // to a file an extension lets pages have.)
    std::shared_ptr<ExtensionWatch> watch = extension_watch(first_party, guard, kind, options.method, container, &options.headers, &options.body);
    bool const judged = watch != nullptr;
    if (!judged)
        watch = std::make_shared<ExtensionWatch>();
    watch->synchronous = script.synchronous;
    ext::Requests& requests = m_extensions->requests();
    // What was sent to an address that is not of the web: a file of an
    // extension's, or a data: URL. An extension may lead a tab to any file
    // of its own; a frame, a picture or a script, as a server may lead
    // anything, only to one its page could ask for.
    auto const read_elsewhere = [&](net::Url const& where, net::Url const& from) -> net::FetchResult {
        net::FetchResult result;
        if (ext::is_extension_scheme(where.scheme)) {
            // (Led there by a server, an extension's own page is no nearer
            // to its files than the server is.)
            net::Url const* requester = first_party ? requester_of(first_party, guard) : nullptr;
            if (!watch->sent_on && (!requester || ext::is_extension_scheme(requester->scheme)))
                requester = &from;
            result = load_extension(where, requester);
            if (watch->pass)
                requests.served(*watch->pass, where, result.response ? &result.response->headers : nullptr);
        } else if (where.scheme == "data" || where.scheme == "about") {
            result = net::fetch(where, net::FetchOptions {});
        } else {
            result.error = "an extension sent the request to " + where.serialize().substr(0, 200) + ", which cannot be read";
        }
        if (!result.response)
            result.failed_at = where;
        else
            result.response->redirected = true;
        return result;
    };
    net::Url url = asked;
    bool withheld = false;
    if (judged) {
        if (std::optional<std::string> refused = extension_say(*watch, url)) {
            net::FetchResult result { std::nullopt, std::move(*refused) };
            if (watch->sent_on)
                result.failed_at = url;
            return result;
        }
        if (!of_the_web(url))
            return read_elsewhere(url, asked);
        withheld = net::withhold_origin(options.headers, asked, url);
    }
    if (script.first) {
        if (std::optional<std::string> refused = script.first(url)) {
            if (watch->pass)
                requests.finished(*watch->pass, url, 0, false, *refused);
            return { std::nullopt, std::move(*refused) };
        }
    }
    if (judged) {
        options.edit_request = [watch, &requests, tap = options.tap](net::Url const& to, std::string const&, std::vector<net::Header>& fields) -> std::optional<std::string> {
            // (What an extension rewrites is not looked at as it arrives.)
            if (tap && watch->pass && requests.filtered(*watch->pass))
                tap->silence();
            return watch->pass ? requests.before_send(*watch->pass, to, fields) : std::nullopt;
        };
        options.edit_response = [watch, &requests, tap = options.tap](net::Url const& from, net::ResponseHead& head) -> std::optional<std::string> {
            std::optional<std::string> refused = watch->pass ? requests.headers_received(*watch->pass, from, head) : std::nullopt;
            if (tap && watch->pass && requests.filtered(*watch->pass))
                tap->silence();
            watch->status = head.status;
            watch->sent_on = watch->pass && std::exchange(watch->pass->sent_on, false);
            return refused;
        };
    }
    options.hop_refusal = [this, watch, judged, inner = std::move(options.hop_refusal)](net::Url& next) -> std::optional<std::string> {
        bool const of_a_file = ext::is_extension_scheme(next.scheme);
        if (!of_the_web(next) && !of_a_file && !watch->sent_on)
            return "unsupported scheme: " + next.scheme;
        if (inner && of_the_web(next)) {
            if (std::optional<std::string> refused = inner(next))
                return refused;
        }
        if (judged && (of_the_web(next) || of_a_file)) {
            // What a redirect makes of a request that sends something
            // (net::fetch does the same).
            if (watch->status == 303 || ((watch->status == 301 || watch->status == 302) && watch->method == "POST")) {
                if (watch->method != "HEAD")
                    watch->method = "GET";
                watch->body = nullptr;
            }
            if (std::optional<std::string> refused = extension_say(*watch, next))
                return refused;
        }
        if (!of_the_web(next)) {
            watch->elsewhere = next;
            return "sent elsewhere by an extension";
        }
        return std::nullopt;
    };
    // (A request that goes without the reader's cookies goes without what
    // they signed in with.)
    if (options.cookie_jar)
        options.sign_in = sign_in_ways(first_party, guard, kind, container, watch);
    net::FetchResult result = net::fetch(url, options);
    if (withheld && result.response)
        result.response->origin_withheld = true;
    if (watch->elsewhere)
        return read_elsewhere(*watch->elsewhere, url);
    // (What a sink took as it came, a file being saved, is past filtering.)
    if (watch->pass && result.response && !result.response->body_taken)
        requests.filter_body(*watch->pass, result.response->body);
    if (watch->pass)
        requests.finished(*watch->pass, result.response ? result.response->final_url : url, result.response ? result.response->status : 0,
            result.response && result.response->from_cache, result.error);
    return result;
}

net::FetchResult ShellLoader::load_subresource(net::Url const& requested, net::Url const& first_party,
    std::string const& referrer, net::ResourceKind kind, net::RequestGuard const& guard, std::string_view container)
{
    net::Url const url = requested_url(requested, &first_party, kind, guard);
    if (std::optional<net::FetchResult> pdf = serve_pdf_resource(url, first_party, "GET", {}))
        return std::move(*pdf);
    if (std::optional<std::string> refused = refusal(url, &first_party, kind, guard, false))
        return { std::nullopt, std::move(*refused) };
    if (url.scheme == "file") {
        // A local page may reference local files, and so may the shell's
        // own about: pages (the new-tab page shows the theme's pictures);
        // a remote one may not.
        if (first_party.scheme != "file" && first_party.scheme != "about")
            return { std::nullopt, "a web page cannot read local files" };
        return load_file(url);
    }
    if (ext::is_extension_scheme(url.scheme))
        return load_extension_told(url, requester_of(&first_party, guard), &first_party, guard, kind, "GET", container); // by the frame that asks, not the page it is in
    // Asked for ahead: what came, or what is on its way, is the answer. Its
    // redirects were judged by the lists alone — the page's policy was not
    // to hand then — so where it ended up is judged by the guard now.
    std::shared_ptr<net::FetchTicket> ahead;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (auto const it = m_ahead.find(ahead_key(url, kind, container)); it != m_ahead.end()) {
            ahead = std::move(it->second.ticket);
            m_ahead.erase(it);
        }
    }
    if (ahead) {
        auto const waited_from = std::chrono::steady_clock::now();
        net::FetchResult result = ahead->take();
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            m_census.of(kind).waited_ms
                += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waited_from).count();
        }
        if (result.response && guard.refusal && result.response->final_url.serialize() != url.serialize()) {
            if (std::optional<std::string> refused = guard.refusal(result.response->final_url, true))
                return { std::nullopt, std::move(*refused) };
        }
        // (Asked for by a page that is gone, and given up with it: this one
        // asks for itself.)
        if (result.response || result.error != net::aborted)
            return checked_response(std::move(result), guard);
    }
    return checked_response(fetch_subresource(url, first_party, referrer, kind, guard, std::string(container)), guard);
}

// The page's say on the response itself (Cross-Origin-Resource-Policy and
// its embedder policy): a refused one is a network error.
net::FetchResult ShellLoader::checked_response(net::FetchResult result, net::RequestGuard const& guard)
{
    if (result.response && guard.response_refusal) {
        if (std::optional<std::string> refused = guard.response_refusal(result.response->final_url, result.response->headers)) {
            if (net_tracing())
                std::cerr << "net: " << trace_stamp() << "refused " << result.response->final_url.serialize().substr(0, 200) << ": " << *refused << "\n";
            return { std::nullopt, std::move(*refused) };
        }
    }
    return result;
}

net::FetchResult ShellLoader::fetch_subresource(net::Url const& url, net::Url const& first_party, std::string const& referrer,
    net::ResourceKind kind, net::RequestGuard const& guard, std::string const& container, std::shared_ptr<net::BodySink> const& sink)
{
    // The PDF viewer's own scheme: answered here, on this thread, for its own page only.
    if (std::optional<net::FetchResult> pdf = serve_pdf_resource(url, first_party, "GET", {}))
        return std::move(*pdf);
    net::FetchOptions options;
    options.cookie_jar = &cookies(container);
    options.first_party = &first_party;
    options.referrer = guard.referrer ? *guard.referrer : guard.client ? default_referrer(&client_of(guard, first_party), url) : referrer;
    options.cache = &cache_for(container);
    options.pool = &m_pool;
    options.transport_security = &m_transport_security;
    options.headers.push_back({ "Accept", default_accept(kind) });
    add_fetch_metadata(options.headers, fetch_destination(kind), fetch_mode(kind), fetch_site(&client_of(guard, first_party), url), false);
    options.hop_refusal = hop_refusal(&first_party, kind, guard);
    options.sink = sink;
    net::FetchResult result = noted(kind, judged_fetch(url, options, &first_party, guard, kind, container));
    if (net_tracing())
        trace_request(options.method.empty() ? "GET" : options.method, url, options.body, result);
    return result;
}

std::string ShellLoader::ahead_key(net::Url const& url, net::ResourceKind kind, std::string_view container)
{
    return std::to_string(static_cast<unsigned>(kind)) + ' ' + std::string(container) + ' ' + url.serialize(true);
}

std::shared_ptr<net::FetchTicket> ShellLoader::prefetch(net::Url const& url, net::Url const& first_party,
    std::string const& referrer, net::ResourceKind kind, std::string_view container,
    std::function<void(net::FetchResult const&)> arrived)
{
    // Only what goes over the network is worth a thread — and a PDF viewer's
    // page, which is drawn — and only what the lists let through is asked
    // for at all.
    if (url.scheme != "http" && url.scheme != "https" && url.scheme != k_pdf_scheme)
        return nullptr;
    if (refusal(url, &first_party, kind, net::RequestGuard {}, false))
        return nullptr;
    std::int64_t const now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::string const key = ahead_key(url, kind, container);
    // Asked for from the window's thread and from pages' (a module graph's
    // next level): what is not found here may be entered by another thread
    // before this one enters it, which the entry below settles.
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        // What nobody claimed within a minute is let go; and no more than a
        // few hundred are kept at once, the oldest going first.
        std::erase_if(m_ahead, [now](auto const& entry) { return now - entry.second.asked_at > 60; });
        while (m_ahead.size() >= 512) {
            auto oldest = m_ahead.begin();
            for (auto it = m_ahead.begin(); it != m_ahead.end(); ++it) {
                if (it->second.asked_at < oldest->second.asked_at)
                    oldest = it;
            }
            m_ahead.erase(oldest);
        }
        // On its way already: the same ticket, unless the page it was asked
        // for is gone and took it along.
        if (auto const it = m_ahead.find(key); it != m_ahead.end()) {
            if (!it->second.stop || !it->second.stop->stopped())
                return it->second.ticket;
            m_ahead.erase(it);
        }
    }
    // The work owns copies: the page that asked may be gone before it runs.
    std::shared_ptr<net::FetchTicket> ticket = m_fetches.submit(
        [this, url, first_party, referrer, kind, held = std::string(container), arrived = std::move(arrived)] {
            net::FetchResult result = fetch_subresource(url, first_party, referrer, kind, net::RequestGuard {}, held);
            if (arrived)
                arrived(result);
            return result;
        });
    std::lock_guard<std::mutex> const lock(m_mutex);
    // Entered by another thread in the meantime: that ticket is the one
    // claimed, and this fetch only warms the cache.
    auto const [entry, entered] = m_ahead.try_emplace(key, Ahead { ticket, now, net::current_request_owner().stop });
    return entered ? ticket : entry->second.ticket;
}

bool ShellLoader::fetch_in_background(net::Url const& url, net::Url const& first_party, std::string const& referrer,
    net::ResourceKind kind, std::string_view container, std::function<void(net::FetchResult const&)> done)
{
    // The page's own path — its lists, its local files, data: — on a thread
    // of the pool; the work owns copies, and the pool waits for it before the
    // loader goes.
    m_fetches.submit([this, url, first_party, referrer, kind, held = std::string(container), done = std::move(done)] {
        net::FetchResult result = load_subresource(url, first_party, referrer, kind, net::RequestGuard {}, held);
        if (done)
            done(result);
        return net::FetchResult {};
    });
    return true;
}

bool ShellLoader::load_resource_in_background(net::Url const& url, net::Url const& first_party, std::string const& referrer,
    net::ResourceRequest const& request, net::RequestGuard const& guard, std::string_view container,
    std::function<void(net::FetchResult const&)> done)
{
    m_fetches.submit([this, url, first_party, referrer, request, guard, held = std::string(container), done = std::move(done)] {
        net::FetchResult result = load_resource(url, first_party, referrer, request, guard, held);
        if (done)
            done(result);
        return net::FetchResult {};
    });
    return true;
}

void ShellLoader::preconnect(net::Url const& url, net::Url const& first_party, bool name_only, std::string_view container)
{
    (void)container; // the pool is shared by every container
    if ((url.scheme != "http" && url.scheme != "https") || !url.has_host() || url.host.empty())
        return;
    // A host the lists keep the page from is not connected to either.
    if (refusal(url, &first_party, net::ResourceKind::Other, net::RequestGuard {}, false))
        return;
    std::int64_t const now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    bool const secure = url.scheme == "https";
    std::string const key = net::origin_key(secure, url.host, url.port.value_or(secure ? 443 : 80));
    {
        // Each origin once in ten seconds: a page names one in its markup,
        // and the scan of the arriving bytes and the whole document's both
        // see it.
        std::lock_guard<std::mutex> const lock(m_mutex);
        std::erase_if(m_warmed, [now](auto const& entry) { return now - entry.second >= 10; });
        if (!m_warmed.emplace(key, now).second)
            return;
    }
    m_warming.submit([this, url, name_only, key] {
        bool done = false;
        if (name_only) {
            done = platform::TcpSocket::look_up(url.host);
        } else {
            net::FetchOptions options;
            options.pool = &m_pool;
            options.transport_security = &m_transport_security;
            done = net::preconnect(url, options);
        }
        if (net_tracing())
            std::cerr << "net: " << trace_stamp() << (name_only ? "dns-prefetch " : "preconnect ") << key
                      << (done ? "" : " (nothing to do)") << "\n";
        return net::FetchResult {};
    });
}

bool ShellLoader::ahead_pending(net::Url const& url, net::ResourceKind kind, std::string_view container)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const it = m_ahead.find(ahead_key(url, kind, container));
    return it != m_ahead.end() && it->second.ticket && !it->second.ticket->done();
}

std::shared_ptr<net::FetchTicket> ShellLoader::load_ahead(net::Url const& url, std::string const& referrer,
    bool bypass_cache, std::string_view container, std::shared_ptr<net::BodyTap> tap)
{
    if (url.scheme != "http" && url.scheme != "https")
        return nullptr;
    return m_fetches.submit([this, url, referrer, bypass_cache, held = std::string(container), tap = std::move(tap)] {
        return load_document(url, referrer, bypass_cache, held, tap);
    });
}

std::shared_ptr<net::FetchTicket> ShellLoader::load_ahead_into(net::Url const& url, std::string const& referrer, bool bypass_cache,
    std::string_view container, std::shared_ptr<net::BodyTap> tap, std::shared_ptr<net::BodySink> sink)
{
    if (url.scheme != "http" && url.scheme != "https")
        return nullptr;
    return m_fetches.submit([this, url, referrer, bypass_cache, held = std::string(container), tap = std::move(tap), sink = std::move(sink)] {
        return load_document(url, referrer, bypass_cache, held, tap, sink);
    });
}

namespace {

// A frame's document offered to a sink, with the page waiting for it: the page
// is answered as soon as the sink has the body.
class FrameSink final : public net::BodySink {
public:
    FrameSink(std::shared_ptr<net::BodySink> inner, net::RequestGuard guard)
        : m_inner(std::move(inner))
        , m_guard(std::move(guard))
    {
    }
    // (The fetch's own thread: what has the body may come on a connection's.)
    void request(net::Url const& url) override
    {
        m_url = url;
        m_answer = net::FetchPool::early_answer();
        m_inner->request(url);
    }
    bool accepts(int status, std::vector<net::Header> const& headers) override
    {
        // What the page may not have is no file of its frame's either.
        if (m_guard.response_refusal && m_guard.response_refusal(m_url, headers))
            return false;
        if (!m_inner->accepts(status, headers))
            return false;
        // (The page goes on from here, and what it lent with it.)
        m_guard = {};
        if (m_answer)
            m_answer({ std::nullopt, "the frame's document is a file to save" });
        return true;
    }
    bool write(std::uint8_t const* data, std::size_t size) override { return m_inner->write(data, size); }
    void end(bool whole) override { m_inner->end(whole); }

private:
    std::shared_ptr<net::BodySink> m_inner;
    net::RequestGuard m_guard;
    net::Url m_url;
    std::function<void(net::FetchResult)> m_answer;
};

}

net::FetchResult ShellLoader::load_frame(net::Url const& requested, net::Url const& first_party, std::string const& referrer,
    net::RequestGuard const& guard, std::string_view container, std::shared_ptr<net::BodySink> sink)
{
    net::ResourceKind const kind = net::ResourceKind::Subdocument;
    net::Url const url = requested_url(requested, &first_party, kind, guard);
    if (!sink || (url.scheme != "http" && url.scheme != "https"))
        return load_subresource(requested, first_party, referrer, kind, guard, container);
    if (std::optional<std::string> refused = refusal(url, &first_party, kind, guard, false))
        return { std::nullopt, std::move(*refused) };
    // It ends with its page while the page waits for it, and not once it is a
    // file: it has a stopper of its own, which the page's stops until then.
    net::RequestOwner owner = net::current_request_owner();
    auto const stop = std::make_shared<net::Stopper>();
    net::Stopper::Cut const with_page(owner.stop, [stop] { stop->stop(); });
    owner.stop = stop;
    net::RequestOwnerScope const asking(std::move(owner));
    std::shared_ptr<net::FetchTicket> const ticket = m_fetches.submit(
        [this, url, first_party, referrer, guard, held = std::string(container), into = std::make_shared<FrameSink>(std::move(sink), guard)] {
            return fetch_subresource(url, first_party, referrer, net::ResourceKind::Subdocument, guard, held, into);
        });
    return checked_response(ticket->take(), guard);
}

net::FetchResult ShellLoader::download(net::Url const& url, std::string const& referrer, std::vector<net::Header> const& headers,
    std::shared_ptr<net::BodySink> const& sink, std::string_view container)
{
    // What is not of the web comes whole, as the loader hands it over.
    if (url.scheme != "http" && url.scheme != "https")
        return Loader::download(url, referrer, headers, sink, container);
    return load_document(url, referrer, true, container, nullptr, sink, &headers);
}

net::FetchResult ShellLoader::load_resource(net::Url const& requested, net::Url const& first_party,
    std::string const& referrer, net::ResourceRequest const& request, net::RequestGuard const& guard,
    std::string_view container)
{
    net::ResourceKind const kind = request.destination == "script" ? net::ResourceKind::Script
        : request.destination == "image"                            ? net::ResourceKind::Image
        : request.destination == "audio" || request.destination == "video" ? net::ResourceKind::Media
        : request.destination == "font"                             ? net::ResourceKind::Font
        : request.beacon                                            ? net::ResourceKind::Ping
                                                                    : net::ResourceKind::Xhr;
    net::Url const url = requested_url(requested, &first_party, kind, guard);
    if (std::optional<net::FetchResult> pdf = serve_pdf_resource(url, first_party, request.method, request.body))
        return std::move(*pdf);
    if (std::optional<std::string> refused = refusal(url, &first_party, kind, guard, false))
        return { std::nullopt, std::move(*refused) };
    if (url.scheme == "file") {
        // (The new-tab page plays the video the reader chose for its
        // wallpaper; a script's own request there reads no file.)
        bool const wallpaper = kind == net::ResourceKind::Media && first_party.scheme == "about" && first_party.serialize_path() == "newtab";
        if (first_party.scheme != "file" && !wallpaper)
            return { std::nullopt, "a web page cannot read local files" };
        if (request.method != "GET" && request.method != "HEAD")
            return { std::nullopt, "a local file takes no " + request.method };
        return load_file(url);
    }
    if (ext::is_extension_scheme(url.scheme)) {
        return load_extension_told(url, requester_of(&first_party, guard), &first_party, guard, kind, request.method, container, &request.headers, &request.body); // by the frame that asks, not the page it is in
    }
    // A script asked for ahead of the parse or of its module graph — a
    // plain GET with the page's cookies, which is what was asked; the Accept
    // a script's fetch carries is the one that went — is the answer, or is
    // on its way and waited for; anything else is fetched here, as before.
    bool const plain_headers = request.headers.empty()
        || (request.headers.size() == 1 && net::find_header(request.headers, "accept") != nullptr
            && request.headers[0].value == "*/*");
    if (kind == net::ResourceKind::Script && request.method == "GET" && plain_headers && request.body.empty()
        && request.credentials && request.follow_redirects) {
        std::shared_ptr<net::FetchTicket> ahead;
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            if (auto const it = m_ahead.find(ahead_key(url, kind, container)); it != m_ahead.end()) {
                ahead = std::move(it->second.ticket);
                m_ahead.erase(it);
            }
        }
        if (ahead) {
            auto const waited_from = std::chrono::steady_clock::now();
            net::FetchResult result = ahead->take();
            {
                std::lock_guard<std::mutex> const lock(m_mutex);
                m_census.of(kind).waited_ms
                    += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waited_from).count();
            }
            if (result.response && guard.refusal && result.response->final_url.serialize() != url.serialize()) {
                if (std::optional<std::string> refused = guard.refusal(result.response->final_url, true))
                    return { std::nullopt, std::move(*refused) };
            }
            if (result.response || result.error != net::aborted)
                return result;
        }
    }
    auto const send = [&](net::Url const& to, net::ResourceRequest const& going, ScriptAsks const& asks) {
        net::FetchOptions options;
        options.cookie_jar = going.credentials ? &cookies(container) : nullptr;
        options.first_party = &first_party;
        options.referrer = guard.referrer ? *guard.referrer : guard.client ? default_referrer(&client_of(guard, first_party), to) : referrer;
        options.cache = &cache_for(container);
        options.pool = &m_pool;
        options.transport_security = &m_transport_security;
        options.method = going.method;
        options.headers = going.headers;
        if (std::none_of(options.headers.begin(), options.headers.end(), [](net::Header const& header) { return ascii_ci_equals(header.name, "accept"); }))
            options.headers.push_back({ "Accept", default_accept(kind) });
        add_fetch_metadata(options.headers, going.destination == "script" ? "script" : "empty", going.no_cors ? "no-cors" : "cors", fetch_site(&client_of(guard, first_party), to), false);
        options.body = going.body;
        options.follow_redirects = going.follow_redirects;
        options.hop_refusal = hop_refusal(&first_party, kind, guard);
        net::FetchResult result = noted(kind, judged_fetch(to, options, &first_party, guard, kind, container, asks));
        if (net_tracing())
            trace_request(options.method.empty() ? "GET" : options.method, to, options.body, result);
        return result;
    };
    ScriptAsks script;
    script.synchronous = request.synchronous;
    script.outlives_page = request.outlives_page || request.beacon;
    if (request.preflight && !request.preflight_refusal)
        return { std::nullopt, "nobody is there to judge the answer to its preflight" };
    if (request.preflight) {
        script.first = [&](net::Url const& to) {
            ScriptAsks ahead;
            ahead.synchronous = request.synchronous;
            ahead.outlives_page = script.outlives_page;
            return request.preflight_refusal(send(to, *request.preflight, ahead));
        };
    }
    return send(url, request, script);
}

std::shared_ptr<net::WebSocket> ShellLoader::open_websocket(net::WebSocket::Request request, net::WebSocket::Events events,
    net::Url const& first_party, net::RequestGuard const& guard, std::string& refused, std::string_view container)
{
    // The lists know a WebSocket as one of the "other" requests (uBlock
    // Origin's $websocket rules are read as $other).
    if (std::optional<std::string> why = refusal(request.url, &first_party, net::ResourceKind::Other, guard, false)) {
        refused = std::move(*why);
        return nullptr;
    }
    request.user_agent = std::string(net::user_agent());
    std::string const jar(container);
    // What is decided of its address, last of all: a socket to a host that
    // asked for HTTPS only is opened over TLS (ws becomes wss as http
    // becomes https), and its cookies are those of the same address over
    // http(s) (RFC 6455 §4.1).
    auto const settle = [this, jar](net::WebSocket::Request& going) {
        going.url = m_transport_security.upgraded(std::move(going.url), unix_seconds());
        net::Url twin = going.url;
        twin.scheme = going.url.scheme == "wss" ? "https" : "http";
        going.cookie = cookies(jar).cookie_header(twin, nullptr, unix_seconds());
        return twin;
    };
    // (A cookie the handshake's answer sets is the server's, HttpOnly or not.)
    auto const handshake_cookie = [this, jar](net::Url const& from, std::string const& line) {
        cookies(jar).store(from, nullptr, { net::Header { "Set-Cookie", line } }, unix_seconds());
    };
    // The reader's extensions next: one may refuse it, or send it elsewhere.
    // They are asked on the socket's own thread, so that the page that opens
    // it never waits for them: the one that answers may be that very page.
    if (std::shared_ptr<ExtensionWatch> const watch = extension_watch(&first_party, guard, net::ResourceKind::Other, "GET", container)) {
        watch->type = ext::RequestType::WebSocket;
        events.sign_in = sign_in_ways(&first_party, guard, net::ResourceKind::Other, container, watch, false);
        auto const at = std::make_shared<net::Url>(request.url);
        auto const twin = std::make_shared<net::Url>(request.url);
        ext::Requests& requests = m_extensions->requests();
        events.ahead = [this, watch, at, twin, settle](net::WebSocket::Request& going) -> std::optional<std::string> {
            if (std::optional<std::string> why = extension_say(*watch, going.url))
                return why;
            if (going.url.scheme != "ws" && going.url.scheme != "wss")
                return "an extension sent the socket to an address that is no socket's";
            *twin = settle(going);
            *at = going.url;
            return std::nullopt;
        };
        // The handshake is told of as any request is, and that it is over
        // once the socket is open.
        events.edit_request = [watch, &requests, at](std::vector<net::Header>& fields) -> std::optional<std::string> {
            return watch->pass ? requests.before_send(*watch->pass, *at, fields) : std::nullopt;
        };
        events.edit_response = [watch, &requests, at](net::ResponseHead& head) -> std::optional<std::string> {
            if (!watch->pass)
                return std::nullopt;
            return requests.headers_received(*watch->pass, *at, head);
        };
        events.shaken = [watch, &requests, at](std::string const& error) {
            if (watch->pass)
                requests.finished(*watch->pass, *at, error.empty() ? 101 : 0, false, error);
        };
        events.set_cookie = [handshake_cookie, twin](std::string const& line) { handshake_cookie(*twin, line); };
    } else {
        events.sign_in = sign_in_ways(&first_party, guard, net::ResourceKind::Other, container, nullptr, false);
        net::Url const twin = settle(request);
        events.set_cookie = [handshake_cookie, twin](std::string const& line) { handshake_cookie(twin, line); };
    }
    if (net_tracing())
        std::cerr << "net: " << trace_stamp() << "websocket " << request.url.serialize().substr(0, 200) << "\n";
    return net::WebSocket::start(std::move(request), std::move(events));
}

std::string ShellLoader::cookies_for(net::Url const& url, std::string_view container, net::Url const* first_party)
{
    // A page is its own first party: what document.cookie sees is what a
    // navigation to the page would send, without the HttpOnly ones. A
    // frame's document has the page's as its first party.
    return cookies(container).cookie_header(url, first_party, unix_seconds(), true);
}

void ShellLoader::set_cookie(net::Url const& url, std::string_view set_cookie_line, std::string_view container, net::Url const* first_party)
{
    std::vector<net::Header> const headers { net::Header { "Set-Cookie", std::string(set_cookie_line) } };
    cookies(container).store(url, first_party, headers, unix_seconds(), true);
}

}
