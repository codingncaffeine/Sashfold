#include "Test.h"

#include "net/Http.h"
#include "net/Stopper.h"
#include "platform/Net.h"
#include "platform/Tls.h"

#include <memory>
#include <chrono>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// The response parser on canned bytes, content decoding against the inflate
// fixtures, and the real socket path against a loopback server thread.

using namespace sashfold;

namespace {

std::filesystem::path g_fixtures;

// Wraps a canned byte buffer as a read callback.
struct CannedSource {
    std::vector<std::uint8_t> data;
    std::size_t at = 0;

    std::ptrdiff_t operator()(std::uint8_t* buffer, std::size_t size)
    {
        if (at >= data.size())
            return 0;
        std::size_t const take = std::min(size, data.size() - at);
        std::memcpy(buffer, data.data() + at, take);
        at += take;
        return static_cast<std::ptrdiff_t>(take);
    }
};

std::optional<net::RawResponse> parse_canned(std::string_view text)
{
    CannedSource source { std::vector<std::uint8_t>(text.begin(), text.end()), 0 };
    auto const read = [&source](std::uint8_t* buffer, std::size_t size) {
        return source(buffer, size);
    };
    return net::read_response(read, 1u << 20);
}

std::string body_text(net::RawResponse const& response)
{
    return std::string(response.body.begin(), response.body.end());
}

std::vector<std::uint8_t> read_file(std::filesystem::path const& path)
{
    std::ifstream file(path, std::ios::binary);
    std::ostringstream stream;
    stream << file.rdbuf();
    std::string const text = std::move(stream).str();
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

// Serves one connection with a fixed response and keeps what the client
// sent: the request head and, when a Content-Length says so, the body.
void serve_capturing(platform::TcpListener& listener, std::string response, std::string& captured)
{
    auto client = listener.accept();
    if (!client)
        return;
    std::uint8_t buffer[4096];
    while (true) {
        std::ptrdiff_t const got = client->receive(buffer, sizeof buffer);
        if (got <= 0)
            break;
        captured.append(reinterpret_cast<char const*>(buffer), static_cast<std::size_t>(got));
        std::size_t const head_end = captured.find("\r\n\r\n");
        if (head_end == std::string::npos)
            continue;
        std::size_t length = 0;
        std::string const head = captured.substr(0, head_end);
        std::size_t const at = head.find("Content-Length: ");
        if (at != std::string::npos)
            length = static_cast<std::size_t>(std::stoul(head.substr(at + 16)));
        if (captured.size() >= head_end + 4 + length)
            break;
    }
    (void)client->send_all(reinterpret_cast<std::uint8_t const*>(response.data()), response.size());
    client->close();
}

// Serves one connection with a fixed response, then exits.
void serve_once(platform::TcpListener& listener, std::string response)
{
    auto client = listener.accept();
    if (!client)
        return;
    // Drain the request head (we only need to unblock the client).
    std::uint8_t buffer[4096];
    (void)client->receive(buffer, sizeof buffer);
    (void)client->send_all(reinterpret_cast<std::uint8_t const*>(response.data()),
        response.size());
    client->close();
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::cerr << "usage: test_http <inflate-fixtures-dir>\n";
        return 2;
    }
    g_fixtures = argv[1];

    // --- Status line and headers ---------------------------------------------
    {
        auto const response = parse_canned("HTTP/1.1 200 OK\r\n"
                                           "Content-Type: text/html; charset=utf-8\r\n"
                                           "Content-Length: 5\r\n"
                                           "\r\n"
                                           "hello");
        CHECK(response.has_value());
        if (response) {
            CHECK_EQ(response->status, 200);
            CHECK_EQ(response->status_text, "OK");
            CHECK_EQ(body_text(*response), "hello");
            std::string const* const type = net::find_header(response->headers, "CONTENT-TYPE");
            CHECK(type && *type == "text/html; charset=utf-8");
        }
    }

    // --- Framing: read to close, no Content-Length ---------------------------
    {
        auto const response = parse_canned("HTTP/1.0 200 OK\r\n\r\nstreamed until the end");
        CHECK(response.has_value());
        if (response)
            CHECK_EQ(body_text(*response), "streamed until the end");
    }

    // --- Chunked, with extensions and trailers -------------------------------
    {
        auto const response = parse_canned("HTTP/1.1 200 OK\r\n"
                                           "Transfer-Encoding: chunked\r\n"
                                           "\r\n"
                                           "4;ext=1\r\nWiki\r\n"
                                           "5\r\npedia\r\n"
                                           "E\r\n in\r\n\r\nchunks.\r\n"
                                           "0\r\n"
                                           "Trailer: ignored\r\n"
                                           "\r\n");
        CHECK(response.has_value());
        if (response)
            CHECK_EQ(body_text(*response), "Wikipedia in\r\n\r\nchunks.");
    }

    // --- Malformed responses are rejected ------------------------------------
    CHECK(!parse_canned("HTTP/2 200\r\n\r\n").has_value());
    CHECK(!parse_canned("HTTP/1.1 20 OK\r\n\r\n").has_value());
    CHECK(!parse_canned("HTTP/1.1 200 OK\r\nBad Header Name: x\r\n\r\n").has_value());
    CHECK(!parse_canned("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort").has_value());
    CHECK(!parse_canned("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n").has_value());

    // --- Content decoding against the independent fixtures -------------------
    {
        auto const raw = read_file(g_fixtures / "hello.raw");
        auto const gzipped = read_file(g_fixtures / "hello.gzip");
        auto const zlibbed = read_file(g_fixtures / "hello.zlib");
        auto const deflated = read_file(g_fixtures / "hello.deflate");
        auto const from_gzip = net::decode_content("gzip", gzipped, 1u << 20);
        CHECK(from_gzip && *from_gzip == raw);
        auto const from_zlib = net::decode_content("deflate", zlibbed, 1u << 20);
        CHECK(from_zlib && *from_zlib == raw);
        auto const from_raw_deflate = net::decode_content("deflate", deflated, 1u << 20);
        CHECK(from_raw_deflate && *from_raw_deflate == raw); // the raw spelling
        CHECK(net::decode_content("identity", raw, 1u << 20).has_value());
        CHECK(!net::decode_content("br", raw, 1u << 20).has_value()); // brotli: not written yet
        // No body under any encoding is no body: a 204 that names one
        // (api.msn.com answers its CORS fetches so) is not a failed fetch.
        for (char const* encoding : { "br", "gzip", "deflate", "x-gzip" }) {
            auto const empty = net::decode_content(encoding, {}, 1u << 20);
            CHECK(empty.has_value() && empty->empty());
        }
    }

    // --- The real socket path, hermetically ----------------------------------
    {
        auto listener = platform::TcpListener::listen_loopback();
        CHECK(listener.has_value());
        if (listener) {
            std::thread server(serve_once, std::ref(*listener),
                std::string("HTTP/1.1 200 OK\r\nContent-Length: 12\r\n\r\nover the top"));
            auto const url = net::parse_url(
                "http://127.0.0.1:" + std::to_string(listener->port()) + "/probe");
            CHECK(url.has_value());
            if (url) {
                net::FetchResult const result = net::fetch(*url);
                CHECK(result.response.has_value());
                if (result.response) {
                    CHECK_EQ(result.response->status, 200);
                    CHECK_EQ(std::string(result.response->body.begin(),
                                 result.response->body.end()),
                        "over the top");
                }
                // The fetch's account: one exchange on a connection opened
                // here, every byte of the response counted on the wire, the
                // clock readings ordered as the steps were.
                CHECK_EQ(result.timing.requests, 1);
                CHECK_EQ(result.timing.reused, 0);
                CHECK_EQ(static_cast<int>(result.timing.bytes), 51);
                CHECK(result.timing.resolve_ms >= 0 && result.timing.connect_ms >= 0);
                CHECK_EQ(result.timing.tls_ms, 0.0);
                CHECK(result.timing.first_byte_ms >= 0 && result.timing.body_ms >= 0);
                CHECK(result.timing.total_ms >= result.timing.first_byte_ms + result.timing.body_ms);
            }
            server.join();
        }
    }

    // --- A redirect chain over real sockets ----------------------------------
    {
        auto second = platform::TcpListener::listen_loopback();
        auto first = platform::TcpListener::listen_loopback();
        CHECK(first.has_value() && second.has_value());
        if (first && second) {
            std::string const hop = "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:"
                + std::to_string(second->port()) + "/landed\r\nContent-Length: 0\r\n\r\n";
            std::thread first_server(serve_once, std::ref(*first), hop);
            std::thread second_server(serve_once, std::ref(*second),
                std::string("HTTP/1.1 200 OK\r\nContent-Length: 7\r\n\r\narrived"));
            auto const url = net::parse_url(
                "http://127.0.0.1:" + std::to_string(first->port()) + "/start");
            CHECK(url.has_value());
            if (url) {
                net::FetchResult const result = net::fetch(*url);
                CHECK(result.response.has_value());
                if (result.response) {
                    CHECK_EQ(std::string(result.response->body.begin(),
                                 result.response->body.end()),
                        "arrived");
                    CHECK_EQ(result.response->final_url.serialize(),
                        "http://127.0.0.1:" + std::to_string(second->port()) + "/landed");
                }
            }
            first_server.join();
            second_server.join();
        }
    }

    // --- A POST with a body and headers, and the redirect that turns it ------
    // into a GET: what a page's fetch() sends through the choke point.
    {
        std::string captured_first;
        std::string captured_second;
        auto second = platform::TcpListener::listen_loopback();
        auto first = platform::TcpListener::listen_loopback();
        CHECK(first.has_value() && second.has_value());
        if (first && second) {
            std::string const hop = "HTTP/1.1 303 See Other\r\nLocation: http://127.0.0.1:"
                + std::to_string(second->port()) + "/next\r\nContent-Length: 0\r\n\r\n";
            std::thread first_server(serve_capturing, std::ref(*first), hop, std::ref(captured_first));
            std::thread second_server(serve_capturing, std::ref(*second),
                std::string("HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ndone"), std::ref(captured_second));
            auto const url = net::parse_url(
                "http://127.0.0.1:" + std::to_string(first->port()) + "/submit");
            CHECK(url.has_value());
            if (url) {
                net::FetchOptions options;
                options.method = "POST";
                options.headers.push_back({ "X-Extra", "1" });
                options.headers.push_back({ "Content-Type", "text/plain" });
                options.headers.push_back({ "Host", "spoofed" }); // the exchange's own; never the caller's
                std::string const body = "hello";
                options.body.assign(body.begin(), body.end());
                net::FetchResult const result = net::fetch(*url, options);
                CHECK(result.response.has_value());
                if (result.response) {
                    CHECK_EQ(std::string(result.response->body.begin(), result.response->body.end()), "done");
                    CHECK(result.response->redirected);
                }
            }
            first_server.join();
            second_server.join();
            CHECK(captured_first.starts_with("POST /submit HTTP/1.1\r\n"));
            CHECK(captured_first.find("X-Extra: 1\r\n") != std::string::npos);
            CHECK(captured_first.find("Content-Type: text/plain\r\n") != std::string::npos);
            CHECK(captured_first.find("Content-Length: 5\r\n") != std::string::npos);
            CHECK(captured_first.find("Host: spoofed") == std::string::npos);
            CHECK(captured_first.ends_with("\r\n\r\nhello"));
            // After the 303: a GET, no body, the body's headers gone, the extra one kept.
            CHECK(captured_second.starts_with("GET /next HTTP/1.1\r\n"));
            CHECK(captured_second.find("Content-Type:") == std::string::npos);
            CHECK(captured_second.find("Content-Length:") == std::string::npos);
            CHECK(captured_second.find("X-Extra: 1\r\n") != std::string::npos);
            CHECK(captured_second.ends_with("\r\n\r\n"));
        }
    }

    // --- A HEAD answers with headers that describe a body that never comes --
    {
        std::string captured;
        auto listener = platform::TcpListener::listen_loopback();
        CHECK(listener.has_value());
        if (listener) {
            std::thread server(serve_capturing, std::ref(*listener),
                std::string("HTTP/1.1 200 OK\r\nContent-Length: 999\r\nContent-Type: text/html\r\n\r\n"), std::ref(captured));
            auto const url = net::parse_url("http://127.0.0.1:" + std::to_string(listener->port()) + "/head");
            CHECK(url.has_value());
            if (url) {
                net::FetchOptions options;
                options.method = "HEAD";
                net::FetchResult const result = net::fetch(*url, options);
                CHECK(result.response.has_value());
                if (result.response) {
                    CHECK_EQ(result.response->status, 200);
                    CHECK(result.response->body.empty());
                    std::string const* const type = net::find_header(result.response->headers, "content-type");
                    CHECK(type && *type == "text/html");
                }
            }
            server.join();
            CHECK(captured.starts_with("HEAD /head HTTP/1.1\r\n"));
        }
    }

    // --- The Origin of a request that redirects take from site to site -------
    // The asker's own is said until a redirect leads from a site that is
    // not the asker's to another; from then on it is "null".
    {
        auto const origin_after = [](char const* asker, char const* from, char const* to) {
            std::vector<net::Header> headers { { "Accept", "*/*" }, { "Origin", asker } };
            bool const withheld = net::withhold_origin(headers, *net::parse_url(from), *net::parse_url(to));
            return headers[1].value + (withheld ? " (withheld)" : "");
        };
        CHECK_EQ(origin_after("http://a.test", "http://a.test/1", "http://b.test/2"), std::string("http://a.test"));
        CHECK_EQ(origin_after("http://a.test", "http://b.test/1", "http://b.test/2"), std::string("http://a.test"));
        CHECK_EQ(origin_after("http://a.test", "http://b.test/1", "http://c.test/2"), std::string("null (withheld)"));
        CHECK_EQ(origin_after("http://a.test", "http://b.test/1", "http://a.test/2"), std::string("null (withheld)"));
        CHECK_EQ(origin_after("null", "http://b.test/1", "http://c.test/2"), std::string("null"));
        std::vector<net::Header> plain { { "Accept", "*/*" } };
        CHECK(!net::withhold_origin(plain, *net::parse_url("http://b.test/1"), *net::parse_url("http://c.test/2")));
        CHECK_EQ(plain.size(), std::size_t { 1 });
    }

    // --- A request cut short ---------------------------------------------------
    // Its page gone, a request that waits for a server that says nothing
    // ends at once, and so does one begun after; one let be is seen through.
    {
        auto listener = platform::TcpListener::listen_loopback();
        CHECK(listener.has_value());
        if (listener) {
            std::atomic<bool> asked = false;
            std::thread silent([&] {
                auto client = listener->accept();
                std::uint8_t byte = 0;
                while (client && client->receive(&byte, 1) > 0)
                    asked = true;
            });
            auto const url = net::parse_url("http://127.0.0.1:" + std::to_string(listener->port()) + "/silent");
            auto page = std::make_unique<net::StopWhenGone>();
            net::FetchOptions options;
            options.stop = page->stopper();
            net::FetchResult result;
            std::thread asking([&] { result = net::fetch(*url, options); });
            while (!asked)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            auto const gone_at = std::chrono::steady_clock::now();
            page.reset();
            asking.join();
            silent.join();
            CHECK(!result.response);
            CHECK_EQ(result.error, std::string("aborted"));
            CHECK(std::chrono::steady_clock::now() - gone_at < std::chrono::seconds(5));
            CHECK_EQ(net::fetch(*url, options).error, std::string("aborted"));
        }
        int cuts = 0;
        auto const stopper = std::make_shared<net::Stopper>();
        {
            net::Stopper::Cut const first(stopper, [&] { ++cuts; });
            stopper->stop_what_runs();
            CHECK(first.done() && !stopper->stopped());
            stopper->stop();
        }
        CHECK_EQ(cuts, 1);
        net::Stopper::Cut const late(stopper, [&] { ++cuts; });
        CHECK(late.done());
        CHECK_EQ(cuts, 2);
        auto const kept = std::make_shared<net::Stopper>();
        kept->let_be();
        net::Stopper::Cut const through(kept, [&] { ++cuts; });
        kept->stop();
        CHECK(!through.done() && !kept->stopped());
        CHECK_EQ(cuts, 2);
    }

    // --- A redirect handed back rather than followed --------------------------
    {
        auto listener = platform::TcpListener::listen_loopback();
        CHECK(listener.has_value());
        if (listener) {
            std::thread server(serve_once, std::ref(*listener),
                std::string("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:1/elsewhere\r\nContent-Length: 0\r\n\r\n"));
            auto const url = net::parse_url("http://127.0.0.1:" + std::to_string(listener->port()) + "/stay");
            CHECK(url.has_value());
            if (url) {
                net::FetchOptions options;
                options.follow_redirects = false;
                net::FetchResult const result = net::fetch(*url, options);
                CHECK(result.response.has_value());
                if (result.response) {
                    CHECK_EQ(result.response->status, 302);
                    CHECK(!result.response->redirected);
                    std::string const* const location = net::find_header(result.response->headers, "location");
                    CHECK(location && *location == "http://127.0.0.1:1/elsewhere");
                }
            }
            server.join();
        }
    }

    // --- https routes through the TLS seam (hermetically) --------------------
    {
        auto const url = net::parse_url("https://127.0.0.1:1/"); // nothing listens
        CHECK(url.has_value());
        if (url) {
            net::FetchResult const result = net::fetch(*url);
            CHECK(!result.response.has_value());
            if (!platform::TlsSocket::available()) {
                // Without a backend the message names the gap instead of
                // pretending to try.
                CHECK(result.error.find("TLS") != std::string::npos);
            }
        }
    }

    // A body told to a tap as it arrives: read a few bytes at a time, the tap
    // holds part of it before the response has ended, all of it after, and
    // the encoding and the policies the headers state; a redirect's body is
    // not kept, and the response after it starts the tap over.
    {
        std::string const text = "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Security-Policy: script-src 'self'\r\n"
                                 "Transfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
        net::BodyTap tap;
        std::size_t at = 0;
        std::size_t seen_midway = 0;
        auto const read = [&](std::uint8_t* buffer, std::size_t size) -> std::ptrdiff_t {
            if (at >= text.size())
                return 0;
            if (at > text.size() - 12 && seen_midway == 0)
                seen_midway = tap.size();
            std::size_t const take = std::min({ size, text.size() - at, std::size_t { 3 } });
            std::memcpy(buffer, text.data() + at, take);
            at += take;
            return static_cast<std::ptrdiff_t>(take);
        };
        std::optional<net::RawResponse> const response = net::read_response(read, 1u << 20, false, &tap);
        CHECK(response.has_value());
        CHECK(seen_midway > 0 && seen_midway < 11);
        net::BodyTap::Snapshot const kept = tap.snapshot();
        CHECK_EQ(std::string(kept.raw.begin(), kept.raw.end()), std::string("hello world"));
        CHECK_EQ(kept.encoding, std::string("gzip"));
        CHECK(kept.policies.size() == 1 && kept.policies[0] == "script-src 'self'");
        CHECK_EQ(kept.response, std::uint64_t { 1 });

        net::BodyTap redirected;
        std::optional<net::RawResponse> const moved = [&] {
            CannedSource source { std::vector<std::uint8_t>(), 0 };
            std::string const hop = "HTTP/1.1 302 Found\r\nLocation: /b\r\nContent-Length: 4\r\n\r\nmove";
            source.data.assign(hop.begin(), hop.end());
            auto const from = [&source](std::uint8_t* buffer, std::size_t size) { return source(buffer, size); };
            return net::read_response(from, 1u << 20, false, &redirected);
        }();
        CHECK(moved.has_value());
        CHECK_EQ(redirected.size(), std::size_t { 0 });
        CHECK_EQ(redirected.snapshot().response, std::uint64_t { 0 });
    }

    return sashfold::test::report("http");
}
