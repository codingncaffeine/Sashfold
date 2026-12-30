// The extensions' say on requests, through the loader that carries the
// requests out: against a server on the loopback, the rules of the fixture
// tests/fixtures/extensions/gatekeeper change what is sent and what comes
// back, and a stand-in for the extension's background — a thread on the
// extensions' bus that listens as its script would (webRequest) — is told
// of every step and answers the ones that wait for it.

#include "core/Json.h"
#include "ext/Api.h"
#include "ext/Requests.h"
#include "ext/Store.h"
#include "net/Proxy.h"
#include "net/RequestOwner.h"
#include "platform/Net.h"
#include "ui/ShellLoader.h"
#include "Test.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace sashfold;
using namespace sashfold::ext;

namespace {

// Answers every request with its own head as the body, so that what was
// sent can be read back; /moved sends the asker on, and /signin sends it
// to an address that is an extension's and no site's.
class EchoServer {
public:
    EchoServer()
        : m_listener(*platform::TcpListener::listen_loopback())
        , m_thread([this] { run(); })
    {
    }

    ~EchoServer()
    {
        m_stop = true;
        if (auto poke = platform::TcpSocket::connect("127.0.0.1", m_listener.port()))
            poke->close();
        m_thread.join();
        for (std::thread& handler : m_handlers)
            handler.join();
    }

    net::Url url(std::string const& path) const { return *net::parse_url("http://127.0.0.1:" + std::to_string(m_listener.port()) + path); }

    std::size_t asked(std::string const& path) const
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        std::size_t count = 0;
        for (std::string const& one : m_asked)
            count += one == path ? 1 : 0;
        return count;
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
        std::string head;
        std::uint8_t buffer[4096];
        while (head.find("\r\n\r\n") == std::string::npos) {
            std::ptrdiff_t const received = client.receive(buffer, sizeof buffer);
            if (received <= 0)
                return;
            head.append(reinterpret_cast<char const*>(buffer), static_cast<std::size_t>(received));
        }
        std::size_t const method_end = head.find(' ');
        std::string const path = head.substr(method_end + 1, head.find(' ', method_end + 1) - method_end - 1);
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            m_asked.push_back(path);
        }
        std::string response;
        if (path == "/moved") {
            response = "HTTP/1.1 303 See Other\r\nLocation: /plain?after\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        } else if (path == "/signin") {
            response = "HTTP/1.1 302 Found\r\nLocation: https://sign-in-end.test/back?code=7#token=9\r\n"
                       "Content-Length: 0\r\nConnection: close\r\n\r\n";
        } else {
            std::string lowered = head;
            for (char& c : lowered)
                c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
            response = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nCache-Control: no-store\r\nSet-Cookie: s=1\r\nX-Origin: server\r\nContent-Length: "
                + std::to_string(lowered.size()) + "\r\nConnection: close\r\n\r\n" + lowered;
        }
        (void)client.send_all(reinterpret_cast<std::uint8_t const*>(response.data()), response.size());
        client.close();
    }

    platform::TcpListener m_listener;
    std::atomic<bool> m_stop = false;
    mutable std::mutex m_mutex;
    std::vector<std::string> m_asked;
    std::vector<std::thread> m_handlers;
    std::thread m_thread;
};

// The part of an extension that listens: on the bus as its background
// would be, taking the events left for it on a thread of its own and
// answering the ones that wait, as `respond` says.
class Listening {
public:
    struct Heard {
        std::string event;
        std::string path; // of the request's address, with its query
        JsonValue details;
    };
    // The answer to an event that waits: a response's JSON, "" for none,
    // "(silent)" to say nothing at all, "(leave)" to leave the bus.
    using Respond = std::function<std::string(Heard const&)>;

    Listening(Store& store, std::string const& extension, Respond respond)
        : m_store(store)
        , m_respond(std::move(respond))
    {
        Context joining;
        joining.extension = extension;
        joining.kind = ContextKind::Background;
        m_id = store.bus().join(joining, [this] {
            {
                std::lock_guard<std::mutex> const lock(m_mutex);
                m_woken = true;
            }
            m_wake.notify_all();
        });
        m_thread = std::thread([this] { run(); });
    }

    ~Listening()
    {
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        m_thread.join();
        m_store.bus().leave(m_id);
    }

    std::string call(std::string_view method, std::string_view args)
    {
        // (Off the thread that fetches, as a background is: a listener is
        // never waited for on its own.)
        ApiAnswer answer;
        std::thread([&] { answer = answer_call(m_store, m_id, method, args); }).join();
        return answer.error.empty() ? answer.json : "error: " + answer.error;
    }

    // What was heard since this was last asked, as "event path" joined by
    // commas; and the events themselves.
    std::vector<Heard> take()
    {
        // (Events told after the request ended — its completion — are on
        // their way for a moment yet.)
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        std::lock_guard<std::mutex> const lock(m_mutex);
        return std::exchange(m_heard, {});
    }
    static std::string names(std::vector<Heard> const& heard)
    {
        std::string out;
        for (Heard const& one : heard)
            out += (out.empty() ? "" : ", ") + one.event + " " + one.path;
        return out;
    }

private:
    void run()
    {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_wake.wait(lock, [this] { return m_woken || m_stop; });
                if (m_stop)
                    return;
                m_woken = false;
            }
            for (std::string const& text : m_store.bus().take(m_id)) {
                std::optional<JsonValue> const event = JsonValue::parse(text);
                JsonValue const* const type = event ? event->get("type") : nullptr;
                if (!type || !type->is_string() || type->as_string() != "webRequest")
                    continue;
                Heard heard;
                heard.event = event->get("event")->as_string();
                heard.details = *event->get("details");
                std::optional<net::Url> const url = net::parse_url(heard.details.get("url")->as_string());
                heard.path = url ? url->serialize_path() + url->search() : std::string("?");
                JsonValue const* const reply = event->get("reply");
                std::string const response = reply ? m_respond(heard) : std::string();
                {
                    std::lock_guard<std::mutex> const lock(m_mutex);
                    m_heard.push_back(heard);
                }
                if (!reply || response == "(silent)")
                    continue;
                if (response == "(leave)") {
                    m_store.bus().leave(m_id);
                    continue;
                }
                char number[32];
                std::snprintf(number, sizeof number, "%.0f", reply->as_number());
                answer_call(m_store, m_id, "webRequest.answer",
                    std::string("{\"reply\":") + number + ",\"response\":" + (response.empty() ? std::string("null") : response) + "}");
            }
        }
    }

    Store& m_store;
    Respond m_respond;
    std::uint64_t m_id = 0;
    std::mutex m_mutex;
    std::condition_variable m_wake;
    bool m_woken = false;
    bool m_stop = false;
    std::vector<Heard> m_heard;
    std::thread m_thread;
};

std::string body_of(net::FetchResult const& result)
{
    return result.response ? std::string(result.response->body.begin(), result.response->body.end()) : "(" + result.error + ")";
}

std::string header_of(net::FetchResult const& result, std::string_view name)
{
    if (!result.response)
        return "(" + result.error + ")";
    std::string all;
    for (net::Header const& header : result.response->headers) {
        std::string lowered = header.name;
        for (char& c : lowered)
            c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        if (lowered == name)
            all += (all.empty() ? "" : "|") + header.value;
    }
    return all.empty() ? std::string("(none)") : all;
}

std::string text_in(JsonValue const& details, std::string_view key)
{
    JsonValue const* const value = details.get(key);
    if (!value)
        return "(none)";
    return value->is_string() ? value->as_string() : json_text(*value);
}

}

// A proxy on loopback that forwards nothing: it wants to be signed in to,
// as `wanted` (the value of a Proxy-Authorization field), and to whoever is
// it serves a line of its own. What it was asked is kept, each request as
// "<its first line's address> [<what it was signed in with>]".
class SignInProxy {
public:
    explicit SignInProxy(std::string wanted)
        : m_wanted(std::move(wanted))
        , m_listener(*platform::TcpListener::listen_loopback())
        , m_thread([this] { run(); })
    {
    }

    ~SignInProxy()
    {
        m_stop = true;
        if (auto poke = platform::TcpSocket::connect("127.0.0.1", m_listener.port()))
            poke->close();
        m_thread.join();
    }

    std::uint16_t port() const { return m_listener.port(); }

    net::ProxyConfig settings() const
    {
        net::ProxyConfig config;
        config.mode = net::ProxyConfig::Mode::Manual;
        config.http = net::parse_proxy_address("127.0.0.1:" + std::to_string(port()));
        return config;
    }

    std::string take()
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        std::string out;
        for (std::string const& one : m_asked)
            out += (out.empty() ? "" : " | ") + one;
        m_asked.clear();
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
            std::size_t const second = line.find(' ', first + 1);
            std::string const address = first == std::string::npos ? line : line.substr(first + 1, second - first - 1);
            std::string signed_in;
            std::string const field = "\r\nProxy-Authorization: ";
            if (std::size_t const at = head.find(field); at != std::string::npos)
                signed_in = head.substr(at + field.size(), head.find("\r\n", at + 2) - at - field.size());
            {
                std::lock_guard<std::mutex> const lock(m_mutex);
                m_asked.push_back(address + " [" + signed_in + "]");
            }
            std::string const answer = signed_in == m_wanted
                ? std::string("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 9\r\nConnection: close\r\n\r\nsigned in")
                : std::string("HTTP/1.1 407 Proxy Authentication Required\r\nProxy-Authenticate: Basic realm=\"the tunnel\"\r\n"
                              "Content-Length: 6\r\nConnection: close\r\n\r\nlocked");
            client->send_all(reinterpret_cast<std::uint8_t const*>(answer.data()), answer.size());
        }
    }

    std::string m_wanted;
    platform::TcpListener m_listener;
    std::mutex m_mutex;
    std::vector<std::string> m_asked;
    std::atomic<bool> m_stop = false;
    std::thread m_thread;
};

int main(int argc, char** argv)
{
    std::string const fixtures = argc > 1 ? argv[1] : "tests/fixtures/extensions";
    std::string const profile = argc > 2 ? argv[2] : "test-extension-loader-store";
    std::string const gatekeeper = "fbimlcngoipamenhiiiahinfkcmfamcd";
    std::error_code error;
    std::filesystem::remove_all(profile, error);
    {
        EchoServer server;
        ui::ShellLoader loader;
        std::shared_ptr<Store> const store = std::make_shared<Store>();
        store->set_directory(profile);
        CHECK(store->install(fixtures + "/gatekeeper", 1000).has_value());
        net::Url const page = server.url("/page");
        net::RequestOwnerScope const asking(net::RequestOwner { 42 });
        auto const fetch = [&](std::string const& path, std::string_view container = {}) {
            return loader.load_resource(server.url(path), page, page.serialize(), net::ResourceRequest {}, net::RequestGuard {}, container);
        };

        // With no extension asked, a request goes as the loader sends it.
        net::FetchResult const before = fetch("/ruled?before");
        CHECK(body_of(before).find("accept-language:") != std::string::npos);
        CHECK(body_of(before).find("x-gate:") == std::string::npos);
        CHECK_EQ(header_of(before, "x-seen"), std::string("(none)"));

        loader.set_extensions(store);
        // --- The rules ------------------------------------------------------------------
        // A header set and one taken out of what is sent; one taken out of
        // what comes back — before anything was made of it: the cookie is
        // not kept — and one added.
        loader.cookies().clear_since(0);
        net::FetchResult const ruled = fetch("/ruled");
        CHECK(body_of(ruled).find("x-gate: open") != std::string::npos);
        CHECK(body_of(ruled).find("accept-language:") == std::string::npos);
        CHECK_EQ(header_of(ruled, "set-cookie"), std::string("(none)"));
        CHECK_EQ(header_of(ruled, "x-seen"), std::string("gatekeeper"));
        CHECK_EQ(header_of(ruled, "x-origin"), std::string("server"));
        CHECK_EQ(loader.cookies_for(server.url("/ruled")), std::string());
        // An address no rule names goes untouched.
        net::FetchResult const plain = fetch("/plain");
        CHECK(body_of(plain).find("accept-language:") != std::string::npos);
        CHECK(body_of(plain).find("x-gate:") == std::string::npos);
        CHECK_EQ(header_of(plain, "set-cookie"), std::string("s=1"));
        CHECK_EQ(loader.cookies_for(server.url("/plain")), std::string("s=1"));
        // Sent elsewhere before it leaves: the first address is never asked
        // for, and the rules of the second apply.
        net::FetchResult const old = fetch("/old");
        CHECK(old.response.has_value());
        if (old.response)
            CHECK_EQ(old.response->final_url.serialize_path(), std::string("/ruled"));
        CHECK(body_of(old).find("x-gate: open") != std::string::npos);
        CHECK_EQ(server.asked("/old"), std::size_t { 0 });
        // Refused: a page's request, and a tab's own document.
        CHECK_EQ(body_of(fetch("/walled")), std::string("(blocked by an extension: Gatekeeper)"));
        CHECK_EQ(body_of(loader.load(server.url("/walled"), "", false)), std::string("(blocked by an extension: Gatekeeper)"));
        CHECK_EQ(server.asked("/walled"), std::size_t { 0 });
        // In a private tab the extension has no say until it is let in.
        CHECK(body_of(fetch("/walled", ui::private_container_name)).find("get /walled") != std::string::npos);
        CHECK(store->set_private_allowed(gatekeeper, true));
        CHECK_EQ(body_of(fetch("/walled", ui::private_container_name)), std::string("(blocked by an extension: Gatekeeper)"));
        CHECK(store->set_private_allowed(gatekeeper, false));

        // --- The listeners --------------------------------------------------------------
        std::unique_ptr<net::StopWhenGone> leaving; // a page that goes while its request is judged
        Listening listening(*store, gatekeeper, [&](Listening::Heard const& heard) -> std::string {
            if (heard.path == "/plain?gone")
                leaving.reset();
            // (As a background that hangs: nothing of these is answered.)
            if (heard.path.starts_with("/silent"))
                return "(silent)";
            if (heard.event == "onBeforeRequest") {
                if (heard.path == "/cancel")
                    return "{\"cancel\":true}";
                if (heard.path == "/swap")
                    return "{\"redirectUrl\":" + json_quoted(server.url("/plain?swapped").serialize()) + "}";
                if (heard.path == "/leave")
                    return "(leave)";
            }
            if (heard.event == "onBeforeSendHeaders" && heard.path == "/plain?headers") {
                // The headers as they were shown, less one, with one more.
                std::string out = "{\"requestHeaders\":[{\"name\":\"X-Listener\",\"value\":\"was here\"}";
                for (JsonValue const& header : heard.details.get("requestHeaders")->as_array()) {
                    if (header.get("name")->as_string() != "Accept")
                        out += "," + json_text(header);
                }
                return out + "]}";
            }
            if (heard.event == "onHeadersReceived" && heard.path == "/plain?headers") {
                std::string out = "{\"responseHeaders\":[{\"name\":\"X-Heard\",\"value\":\"yes\"}";
                for (JsonValue const& header : heard.details.get("responseHeaders")->as_array()) {
                    if (header.get("name")->as_string() != "X-Origin")
                        out += "," + json_text(header);
                }
                return out + "]}";
            }
            if (heard.event == "onHeadersReceived" && heard.path == "/late")
                return "{\"cancel\":true}";
            return {};
        });
        std::string const here = "{\"urls\":[\"*://127.0.0.1/*\"]}";
        CHECK_EQ(listening.call("webRequest.listen", "{\"event\":\"onBeforeRequest\",\"listener\":1,\"filter\":{\"urls\":[\"nonsense\"]},\"extra\":[]}"),
            std::string("error: 'nonsense' is not a valid URL pattern."));
        CHECK_EQ(listening.call("webRequest.listen", "{\"event\":\"onBeforeRequest\",\"listener\":1,\"filter\":" + here + ",\"extra\":[\"blocking\"]}"),
            std::string("null"));
        CHECK_EQ(listening.call("webRequest.listen",
                     "{\"event\":\"onBeforeSendHeaders\",\"listener\":2,\"filter\":" + here + ",\"extra\":[\"blocking\",\"requestHeaders\"]}"),
            std::string("null"));
        CHECK_EQ(listening.call("webRequest.listen", "{\"event\":\"onSendHeaders\",\"listener\":3,\"filter\":" + here + ",\"extra\":[\"requestHeaders\"]}"),
            std::string("null"));
        CHECK_EQ(listening.call("webRequest.listen",
                     "{\"event\":\"onHeadersReceived\",\"listener\":4,\"filter\":" + here + ",\"extra\":[\"blocking\",\"responseHeaders\"]}"),
            std::string("null"));
        for (std::string const event : { "onBeforeRedirect", "onResponseStarted", "onCompleted", "onErrorOccurred" })
            CHECK_EQ(listening.call("webRequest.listen", "{\"event\":\"" + event + "\",\"listener\":5,\"filter\":" + here + ",\"extra\":[]}"), std::string("null"));
        // A listener for pictures alone hears nothing of what follows.
        CHECK_EQ(listening.call("webRequest.listen", "{\"event\":\"onCompleted\",\"listener\":6,\"filter\":{\"urls\":[\"<all_urls>\"],\"types\":[\"image\"]},\"extra\":[]}"),
            std::string("null"));

        // Every step of a request, in order, each told of the same request.
        CHECK(body_of(fetch("/plain?one")).find("get /plain?one") != std::string::npos);
        std::vector<Listening::Heard> heard = listening.take();
        CHECK_EQ(Listening::names(heard),
            std::string("onBeforeRequest /plain?one, onBeforeSendHeaders /plain?one, onSendHeaders /plain?one, onHeadersReceived /plain?one, "
                        "onResponseStarted /plain?one, onCompleted /plain?one"));
        if (heard.size() == 6) {
            JsonValue const& first = heard[0].details;
            CHECK_EQ(text_in(first, "tabId"), std::string("42"));
            CHECK_EQ(text_in(first, "type"), std::string("xmlhttprequest"));
            CHECK_EQ(text_in(first, "method"), std::string("GET"));
            CHECK_EQ(text_in(first, "frameId"), std::string("0"));
            CHECK_EQ(text_in(first, "initiator"), page.serialize_origin());
            CHECK(first.get("originUrl") == nullptr); // Firefox's word for it, and this extension is Chrome's
            CHECK(first.get("documentUrl") == nullptr);
            CHECK(first.get("thirdParty") == nullptr);
            CHECK(first.get("requestHeaders") == nullptr); // not asked for, not shown
            std::string const request = text_in(first, "requestId");
            for (Listening::Heard const& one : heard)
                CHECK_EQ(text_in(one.details, "requestId"), request);
            CHECK(text_in(heard[1].details, "requestHeaders").find("{\"name\":\"User-Agent\",") != std::string::npos);
            CHECK(text_in(heard[2].details, "requestHeaders").find("{\"name\":\"Accept\",") != std::string::npos);
            CHECK_EQ(text_in(heard[3].details, "statusCode"), std::string("200"));
            CHECK(text_in(heard[3].details, "responseHeaders").find("{\"name\":\"X-Origin\",\"value\":\"server\"}") != std::string::npos);
            CHECK(heard[4].details.get("responseHeaders") == nullptr);
            CHECK_EQ(text_in(heard[5].details, "statusCode") + " " + text_in(heard[5].details, "fromCache"), std::string("200 false"));
        }
        // Refused by a listener: it never leaves, and the listeners are told how it ended.
        CHECK_EQ(body_of(fetch("/cancel")), std::string("(blocked by an extension: Gatekeeper)"));
        CHECK_EQ(server.asked("/cancel"), std::size_t { 0 });
        heard = listening.take();
        CHECK_EQ(Listening::names(heard), std::string("onBeforeRequest /cancel, onErrorOccurred /cancel"));
        if (heard.size() == 2)
            CHECK_EQ(text_in(heard[1].details, "error"), std::string("net::ERR_BLOCKED_BY_CLIENT"));
        // Sent elsewhere by a listener: the new address is a request the listeners hear of too.
        net::FetchResult const swapped = fetch("/swap");
        CHECK(body_of(swapped).find("get /plain?swapped") != std::string::npos);
        CHECK_EQ(server.asked("/swap"), std::size_t { 0 });
        heard = listening.take();
        CHECK(Listening::names(heard).starts_with("onBeforeRequest /swap, onBeforeRedirect /swap, onBeforeRequest /plain?swapped, onBeforeSendHeaders /plain?swapped"));
        if (heard.size() > 2)
            CHECK_EQ(text_in(heard[0].details, "requestId"), text_in(heard[1].details, "requestId"));
        // Headers changed by a listener, both ways: what it took out is
        // gone, what it added is there, and the rest is as it was.
        net::FetchResult const headed = fetch("/plain?headers");
        CHECK(body_of(headed).find("x-listener: was here") != std::string::npos);
        CHECK(body_of(headed).find("\r\naccept:") == std::string::npos);
        CHECK(body_of(headed).find("accept-language:") != std::string::npos);
        CHECK_EQ(header_of(headed, "x-heard"), std::string("yes"));
        CHECK_EQ(header_of(headed, "x-origin"), std::string("(none)"));
        CHECK_EQ(header_of(headed, "content-type"), std::string("text/plain"));
        heard = listening.take();
        if (heard.size() == 6)
            CHECK(text_in(heard[2].details, "requestHeaders").find("{\"name\":\"X-Listener\",\"value\":\"was here\"}") != std::string::npos); // as it was sent
        // A request that has to be asked for first (a CORS preflight): the
        // listeners have their say on it before anything is asked, one they
        // refuse is never asked about, and one the server's answer refuses
        // is not sent.
        net::ResourceRequest question;
        question.method = "OPTIONS";
        question.credentials = false;
        question.headers = { { "Origin", "http://elsewhere.test" }, { "Access-Control-Request-Method", "PUT" } };
        net::ResourceRequest asking_first;
        asking_first.method = "PUT";
        asking_first.preflight = std::make_shared<net::ResourceRequest const>(question);
        std::string answered; // what the question's answer was, as it was judged
        std::optional<std::string> judgement;
        asking_first.preflight_refusal = [&](net::FetchResult const& result) {
            answered += body_of(result).substr(0, 8);
            return judgement;
        };
        auto const ask_first = [&](std::string const& path) {
            answered.clear();
            return body_of(loader.load_resource(server.url(path), page, page.serialize(), asking_first, net::RequestGuard {}, {}));
        };
        CHECK_EQ(ask_first("/plain?asked").substr(0, 16), std::string("put /plain?asked"));
        CHECK_EQ(answered, std::string("options "));
        CHECK_EQ(server.asked("/plain?asked"), std::size_t { 2 });
        CHECK_EQ(Listening::names(listening.take()),
            std::string("onBeforeRequest /plain?asked, onBeforeSendHeaders /plain?asked, onSendHeaders /plain?asked, onHeadersReceived /plain?asked, "
                        "onResponseStarted /plain?asked, onCompleted /plain?asked"));
        CHECK_EQ(ask_first("/cancel"), std::string("(blocked by an extension: Gatekeeper)"));
        CHECK_EQ(answered, std::string());
        CHECK_EQ(server.asked("/cancel"), std::size_t { 0 });
        (void)listening.take();
        judgement = "not allowed";
        CHECK_EQ(ask_first("/plain?forbidden"), std::string("(not allowed)"));
        CHECK_EQ(server.asked("/plain?forbidden"), std::size_t { 1 });
        CHECK_EQ(Listening::names(listening.take()), std::string("onBeforeRequest /plain?forbidden, onErrorOccurred /plain?forbidden"));
        // A page that goes takes its requests along, and the listeners hear
        // how each ended; what it asked for with keepalive is seen through.
        leaving = std::make_unique<net::StopWhenGone>();
        net::RequestOwner on_its_way_out { 42 };
        on_its_way_out.stop = leaving->stopper();
        net::ResourceRequest lasting;
        lasting.outlives_page = true;
        {
            net::RequestOwnerScope const asked_by(on_its_way_out);
            CHECK_EQ(body_of(fetch("/plain?gone")), std::string("(aborted)"));
            CHECK_EQ(server.asked("/plain?gone"), std::size_t { 0 });
            heard = listening.take();
            CHECK_EQ(Listening::names(heard), std::string("onBeforeRequest /plain?gone, onErrorOccurred /plain?gone"));
            if (!heard.empty())
                CHECK_EQ(text_in(heard.back().details, "error"), std::string("net::ERR_ABORTED"));
            CHECK_EQ(body_of(loader.load_resource(server.url("/plain?lasting"), page, page.serialize(), lasting, net::RequestGuard {}, {})).substr(0, 18),
                std::string("get /plain?lasting"));
            (void)listening.take();
        }
        // A beacon is a request of its own kind, and says it does not mean to read the answer.
        net::ResourceRequest beacon;
        beacon.method = "POST";
        beacon.beacon = beacon.no_cors = true;
        net::FetchResult const beaconed = loader.load_resource(server.url("/plain?beacon"), page, page.serialize(), beacon, net::RequestGuard {}, "");
        CHECK(body_of(beaconed).find("post /plain?beacon") != std::string::npos);
        CHECK(body_of(beaconed).find("sec-fetch-mode: no-cors") != std::string::npos);
        heard = listening.take();
        CHECK(!heard.empty());
        if (!heard.empty())
            CHECK_EQ(text_in(heard[0].details, "type"), std::string("ping"));
        // --- A sign-in's end ------------------------------------------------------------
        // The page a sign-in was opened in is sent by the service to the
        // extension's own address: the request for it is refused where it
        // stands, and the address kept whole, with what follows its `#`.
        // A page of another sign-in, or of none, is not watched, and
        // neither is anything but the page's own document.
        {
            std::string const end = "https://sign-in-end.test/";
            store->requests().watch_flow(5, { end });
            CHECK(store->requests().active());
            {
                net::RequestOwnerScope const other(net::RequestOwner { 42, 0, -1, 6 });
                CHECK(body_of(loader.load(server.url("/signin"), "", false)).find("blocked by an extension") == std::string::npos);
            }
            {
                net::RequestOwnerScope const signing(net::RequestOwner { 42, 0, -1, 5 });
                (void)fetch("/signin"); // a request of the page's, and not its document
                CHECK(!store->requests().flow_ended(5).has_value());
                CHECK_EQ(body_of(loader.load(server.url("/signin"), "", false)), std::string("(blocked by an extension: the sign-in it was opened for)"));
            }
            CHECK_EQ(store->requests().flow_ended(5).value_or("(not ended)"), end + "back?code=7#token=9");
            CHECK(!store->requests().flow_ended(5).has_value()); // handed over once
            store->requests().watch_flow(7, { end });
            store->requests().forget_flow(7);
            net::RequestOwnerScope const forgotten(net::RequestOwner { 42, 0, -1, 7 });
            CHECK(body_of(loader.load(server.url("/signin"), "", false)).find("the sign-in") == std::string::npos);
            heard = listening.take();
        }
        // A server's redirect is told of, and what it leads to is the same request.
        CHECK(body_of(fetch("/moved")).find("get /plain?after") != std::string::npos);
        heard = listening.take();
        CHECK_EQ(Listening::names(heard),
            std::string("onBeforeRequest /moved, onBeforeSendHeaders /moved, onSendHeaders /moved, onHeadersReceived /moved, onBeforeRedirect /moved, "
                        "onBeforeRequest /plain?after, onBeforeSendHeaders /plain?after, onSendHeaders /plain?after, onHeadersReceived /plain?after, "
                        "onResponseStarted /plain?after, onCompleted /plain?after"));
        if (heard.size() == 11) {
            CHECK_EQ(text_in(heard[4].details, "redirectUrl"), server.url("/plain?after").serialize());
            CHECK_EQ(text_in(heard[4].details, "statusCode"), std::string("303"));
            CHECK_EQ(text_in(heard[5].details, "requestId"), text_in(heard[0].details, "requestId"));
        }
        // Refused once its headers came: it was asked for, and nothing of it is handed on.
        CHECK_EQ(body_of(fetch("/late")), std::string("(blocked by an extension: Gatekeeper)"));
        CHECK_EQ(server.asked("/late"), std::size_t { 1 });
        heard = listening.take();
        CHECK(Listening::names(heard).ends_with("onHeadersReceived /late, onErrorOccurred /late"));
        // A private tab's requests are not told to an extension kept out of those.
        CHECK(body_of(fetch("/plain?private", ui::private_container_name)).find("get /plain?private") != std::string::npos);
        CHECK_EQ(Listening::names(listening.take()), std::string());
        // A listener taken away hears no more.
        CHECK_EQ(listening.call("webRequest.unlisten", "{\"event\":\"onSendHeaders\",\"listener\":3}"), std::string("null"));
        fetch("/plain?less");
        CHECK(Listening::names(listening.take()).find("onSendHeaders") == std::string::npos);
        // A listener that says nothing is waited for as long as there is
        // patience, once: from then on it is told and not waited for, until
        // it answers a request again.
        store->requests().set_patience(std::chrono::milliseconds(400));
        auto const timed = [&](std::string const& path) {
            auto const began = std::chrono::steady_clock::now();
            std::string const body = body_of(fetch(path));
            return std::make_pair(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count(), body);
        };
        auto const [first_wait, first_body] = timed("/silent-one");
        CHECK(first_body.find("get /silent-one") != std::string::npos); // let through, unanswered
        CHECK(first_wait >= 400 && first_wait < 2000);
        auto const [second_wait, second_body] = timed("/silent-two");
        CHECK(second_body.find("get /silent-two") != std::string::npos);
        CHECK(second_wait < 300);
        auto const [cancel_wait, cancel_body] = timed("/cancel"); // told, answered, and the answer not waited for
        CHECK(cancel_body.find("get /cancel") != std::string::npos);
        CHECK(cancel_wait < 300);
        std::this_thread::sleep_for(std::chrono::milliseconds(100)); // its answer arrives: it answers again
        CHECK_EQ(body_of(fetch("/cancel")), std::string("(blocked by an extension: Gatekeeper)"));
        store->requests().set_patience(std::chrono::milliseconds(5000));
        listening.take();
        // The part of the extension that was to answer goes while a request
        // waits on it: the request goes on, at once.
        auto const from = std::chrono::steady_clock::now();
        CHECK(body_of(fetch("/leave")).find("get /leave") != std::string::npos);
        CHECK(std::chrono::steady_clock::now() - from < std::chrono::seconds(2));
        CHECK(!store->requests().waiting());
        CHECK_EQ(Listening::names(listening.take()), std::string("onBeforeRequest /leave"));
        // And with it gone, no one listens.
        fetch("/plain?after-leaving");
        CHECK_EQ(Listening::names(listening.take()), std::string());

        // --- The cookies API, over the loader's own jar -------------------------------------
        Context asking_page;
        asking_page.extension = gatekeeper;
        std::uint64_t const asker = store->bus().join(asking_page, [] {});
        auto const cookies = [&](std::string const& verb, std::string const& details) {
            ApiAnswer const answer = answer_call(*store, asker, "cookies." + verb, "{\"details\":" + details + "}");
            return answer.error.empty() ? answer.json : "error: " + answer.error;
        };
        loader.cookies().clear_since(0);
        fetch("/plain?cookie"); // the server sets one
        std::string const home = json_quoted(server.url("/").serialize());
        CHECK_EQ(cookies("get", "{\"url\":" + home + ",\"name\":\"s\"}"),
            std::string("{\"name\":\"s\",\"value\":\"1\",\"domain\":\"127.0.0.1\",\"hostOnly\":true,\"path\":\"/\",\"secure\":false,\"httpOnly\":false,"
                        "\"sameSite\":\"unspecified\",\"session\":true,\"storeId\":\"0\"}"));
        CHECK_EQ(cookies("get", "{\"url\":" + home + ",\"name\":\"none\"}"), std::string("null"));
        // One the extension sets is one the site's requests carry, where its path covers them.
        std::string const set = cookies("set", "{\"url\":\"http://www.redirect.test/a/b\",\"name\":\"kept\",\"value\":\"yes\",\"path\":\"/a\",\"expirationDate\":4102444800}");
        CHECK_EQ(set, std::string("{\"name\":\"kept\",\"value\":\"yes\",\"domain\":\"www.redirect.test\",\"hostOnly\":true,\"path\":\"/a\",\"secure\":false,"
                                  "\"httpOnly\":false,\"sameSite\":\"unspecified\",\"session\":false,\"expirationDate\":4102444800,\"storeId\":\"0\"}"));
        CHECK_EQ(loader.cookies_for(*net::parse_url("http://www.redirect.test/a/x")), std::string("kept=yes"));
        CHECK_EQ(loader.cookies_for(*net::parse_url("http://www.redirect.test/other")), std::string());
        // All of them it may see, or those of a site and its hosts; never a site's it has no leave for.
        loader.set_cookie(*net::parse_url("http://elsewhere.test/"), "hidden=1");
        auto const names_in = [](std::string const& list) {
            std::string names;
            std::optional<JsonValue> const parsed = JsonValue::parse(list);
            for (JsonValue const& one : parsed && parsed->is_array() ? parsed->as_array() : JsonValue::Array {})
                names += (names.empty() ? "" : ",") + one.get("name")->as_string();
            return names;
        };
        CHECK_EQ(names_in(cookies("getAll", "{}")), std::string("s,kept"));
        CHECK_EQ(names_in(cookies("getAll", "{\"domain\":\"redirect.test\"}")), std::string("kept"));
        CHECK_EQ(names_in(cookies("getAll", "{\"url\":\"http://www.redirect.test/other\"}")), std::string());
        CHECK_EQ(names_in(cookies("getAll", "{\"session\":true}")), std::string("s"));
        CHECK_EQ(cookies("set", "{\"url\":\"http://elsewhere.test/\",\"name\":\"x\",\"value\":\"1\"}"),
            std::string("error: No host permissions for cookies at url: \"http://elsewhere.test/\"."));
        CHECK_EQ(cookies("get", "{\"url\":\"http://elsewhere.test/\",\"name\":\"hidden\"}"),
            std::string("error: No host permissions for cookies at url: \"http://elsewhere.test/\"."));
        // Taken away, it is gone from the jar.
        CHECK_EQ(cookies("remove", "{\"url\":\"http://www.redirect.test/a/b\",\"name\":\"kept\"}"),
            std::string("{\"url\":\"http://www.redirect.test/a/b\",\"name\":\"kept\",\"storeId\":\"0\"}"));
        CHECK_EQ(loader.cookies_for(*net::parse_url("http://www.redirect.test/a/x")), std::string());
        CHECK_EQ(cookies("remove", "{\"url\":\"http://www.redirect.test/a/b\",\"name\":\"kept\"}"), std::string("null"));
        // The private tabs' jar is another, and closed to an extension kept out of those.
        CHECK_EQ(cookies("getAll", "{\"storeId\":\"1\"}"), std::string("error: The extension is not allowed into private tabs."));
        CHECK(store->set_private_allowed(gatekeeper, true));
        CHECK_EQ(names_in(cookies("getAll", "{\"storeId\":\"1\"}")), std::string("s")); // what the private fetches above were sent
        CHECK_EQ(cookies("getAllCookieStores", "{}"), std::string("[{\"id\":\"0\",\"tabIds\":[]}]"));
        store->bus().leave(asker);
    }
    // --- A proxy that asks to be signed in to ----------------------------------------
    // An extension that listens for it (webRequest.onAuthRequired) is told
    // who asks and how, and what it answers with is what the request goes
    // again with; with no one to answer, or told to give up, the proxy's
    // own answer is the response. The fixture is tests/fixtures/extensions/
    // tunnel; the host fetched from is no host, so a response can only have
    // come through the proxy.
    {
        std::string const kept_in = profile + "-proxy";
        std::filesystem::remove_all(kept_in, error);
        ui::ShellLoader loader;
        std::shared_ptr<Store> const store = std::make_shared<Store>();
        store->set_directory(kept_in);
        CHECK(store->install(fixtures + "/tunnel", 1000).has_value());
        std::string const tunnel = store->list().empty() ? std::string() : store->list().front().id;
        loader.set_extensions(store);
        net::Url const page = *net::parse_url("http://origin.test/page");
        auto const fetch = [&](std::string const& path) {
            return loader.load_resource(*net::parse_url("http://origin.test" + path), page, page.serialize(), net::ResourceRequest {},
                net::RequestGuard {}, {});
        };
        auto const status_of = [](net::FetchResult const& result) { return result.response ? result.response->status : 0; };
        std::string const right = "Basic dHVubmVsOmtleQ=="; // tunnel:key
        std::string const answers_right = "{\"authCredentials\":{\"username\":\"tunnel\",\"password\":\"key\"}}";
        std::string const listens = "{\"event\":\"onAuthRequired\",\"listener\":1,\"filter\":{\"urls\":[\"<all_urls>\"]},\"extra\":[\"asyncBlocking\"]}";

        // With no one listening, the proxy's own answer is the response.
        {
            SignInProxy proxy(right);
            net::set_proxy_config(proxy.settings());
            net::FetchResult const unasked = fetch("/one");
            CHECK_EQ(status_of(unasked), 407);
            CHECK_EQ(body_of(unasked), std::string("locked"));
            CHECK_EQ(proxy.take(), std::string("http://origin.test/one []"));
        }
        // One that listens and answers: told once, and the request goes
        // again signed in. What worked is used from then on without asking.
        {
            SignInProxy proxy(right);
            net::set_proxy_config(proxy.settings());
            Listening listening(*store, tunnel, [&](Listening::Heard const&) { return answers_right; });
            // (Its manifest asks to answer sign-ins, and for no other say over requests.)
            CHECK_EQ(listening.call("webRequest.listen", listens), std::string("null"));
            CHECK_EQ(listening.call("webRequest.listen", "{\"event\":\"onBeforeRequest\",\"listener\":2,\"filter\":{},\"extra\":[\"blocking\"]}"),
                std::string("error: You do not have permission to use blocking webRequest listeners. Be sure to declare the webRequestBlocking permission in your manifest."));
            net::FetchResult const served = fetch("/two");
            CHECK_EQ(status_of(served), 200);
            CHECK_EQ(body_of(served), std::string("signed in"));
            CHECK_EQ(proxy.take(), std::string("http://origin.test/two [] | http://origin.test/two [" + right + "]"));
            std::vector<Listening::Heard> const heard = listening.take();
            CHECK_EQ(Listening::names(heard), std::string("onAuthRequired /two"));
            if (heard.size() == 1) {
                JsonValue const& details = heard.front().details;
                CHECK_EQ(text_in(details, "isProxy"), std::string("true"));
                CHECK_EQ(text_in(details, "scheme"), std::string("basic"));
                CHECK_EQ(text_in(details, "realm"), std::string("the tunnel"));
                CHECK_EQ(text_in(details, "statusCode"), std::string("407"));
                JsonValue const* const challenger = details.get("challenger");
                CHECK(challenger != nullptr);
                if (challenger) {
                    CHECK_EQ(text_in(*challenger, "host"), std::string("127.0.0.1"));
                    CHECK_EQ(text_in(*challenger, "port"), std::to_string(proxy.port()));
                }
            }
            net::FetchResult const again = fetch("/three");
            CHECK_EQ(status_of(again), 200);
            CHECK_EQ(proxy.take(), std::string("http://origin.test/three [" + right + "]"));
            CHECK(listening.take().empty());
        }
        // One whose first answer is refused is told again, and may answer better.
        {
            SignInProxy proxy(right);
            net::set_proxy_config(proxy.settings());
            int asked = 0;
            Listening listening(*store, tunnel, [&](Listening::Heard const&) {
                return ++asked == 1 ? std::string("{\"authCredentials\":{\"username\":\"tunnel\",\"password\":\"wrong\"}}") : answers_right;
            });
            CHECK_EQ(listening.call("webRequest.listen", listens), std::string("null"));
            CHECK_EQ(status_of(fetch("/four")), 200);
            CHECK_EQ(asked, 2);
            CHECK_EQ(proxy.take(),
                std::string("http://origin.test/four [] | http://origin.test/four [Basic dHVubmVsOndyb25n] | http://origin.test/four [" + right + "]"));
        }
        // One that says to give up: the proxy's answer stands, asked once.
        {
            SignInProxy proxy(right);
            net::set_proxy_config(proxy.settings());
            Listening listening(*store, tunnel, [](Listening::Heard const&) { return std::string("{\"cancel\":true}"); });
            CHECK_EQ(listening.call("webRequest.listen", listens), std::string("null"));
            CHECK_EQ(status_of(fetch("/five")), 407);
            CHECK_EQ(proxy.take(), std::string("http://origin.test/five []"));
            CHECK_EQ(Listening::names(listening.take()), std::string("onAuthRequired /five"));
        }
        // One that is told and says nothing is not waited for past its time,
        // and the proxy's answer stands.
        {
            SignInProxy proxy(right);
            net::set_proxy_config(proxy.settings());
            store->requests().set_patience(std::chrono::milliseconds(200));
            Listening listening(*store, tunnel, [](Listening::Heard const&) { return std::string("(silent)"); });
            CHECK_EQ(listening.call("webRequest.listen", listens), std::string("null"));
            auto const started = std::chrono::steady_clock::now();
            CHECK_EQ(status_of(fetch("/six")), 407);
            auto const took = std::chrono::steady_clock::now() - started;
            CHECK(took >= std::chrono::milliseconds(200) && took < std::chrono::seconds(4));
            store->requests().set_patience(std::chrono::milliseconds(5000));
        }
        net::set_proxy_config({});
        net::set_proxy_auth_ask(nullptr);
        std::filesystem::remove_all(kept_in, error);
    }
    std::filesystem::remove_all(profile, error);
    return test::report("test_extension_loader");
}
