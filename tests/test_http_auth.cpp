#include "Test.h"

#include "net/Filters.h"
#include "net/Http.h"
#include "net/HttpAuth.h"
#include "platform/Net.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// Signing in to a site: how a server's challenges are read, the answers
// computed for them (the examples of RFC 7617, RFC 7616 and RFC 2617, and
// values worked out apart from this code), what is remembered and where it
// is sent, and fetches from a server on loopback that asks for it.

using namespace sashfold;

namespace {

net::Url url_of(std::string_view text) { return *net::parse_url(text); }

net::HttpChallenge challenge_of(std::string_view field)
{
    std::vector<net::HttpChallenge> const all = net::parse_challenges(field);
    return all.empty() ? net::HttpChallenge {} : all.front();
}

bool holds(std::string const& text, std::string_view part) { return text.find(part) != std::string::npos; }

void test_parsing()
{
    net::HttpChallenge const plain = challenge_of("Basic realm=\"The \\\"inner\\\" room\"");
    CHECK_EQ(plain.scheme, std::string("basic"));
    CHECK_EQ(plain.realm(), std::string("The \"inner\" room"));

    // Several in one field, a comma inside a quoted value, a scheme with a
    // token in place of parameters, and names in any case.
    std::vector<net::HttpChallenge> const all
        = net::parse_challenges("Negotiate, NTLM TlRMTVNTUAAB==, DIGEST Realm=\"a, b\", nonce=\"n\" , QOP=\"auth,auth-int\", Basic realm=c d");
    CHECK_EQ(all.size(), std::size_t { 4 });
    if (all.size() == 4) {
        CHECK_EQ(all[0].scheme, std::string("negotiate"));
        CHECK_EQ(all[1].scheme, std::string("ntlm"));
        CHECK_EQ(all[1].token, std::string("TlRMTVNTUAAB=="));
        CHECK_EQ(all[2].scheme, std::string("digest"));
        CHECK_EQ(all[2].realm(), std::string("a, b"));
        CHECK(all[2].parameter("qop") && *all[2].parameter("qop") == "auth,auth-int");
        CHECK_EQ(all[3].scheme, std::string("basic"));
        CHECK_EQ(all[3].realm(), std::string("c d"));
    }
    // What is no challenge makes none, and nothing it holds runs off the end.
    CHECK(net::parse_challenges("").empty());
    CHECK(net::parse_challenges(" , ,, ").empty());
    CHECK_EQ(challenge_of("Basic realm=\"open").realm(), std::string("open"));
    CHECK_EQ(challenge_of("Basic realm=\"open\\").scheme, std::string("basic"));
    CHECK_EQ(challenge_of("Basic realm=").realm(), std::string());
    CHECK(net::parse_challenges("\"\"\"===").size() < 4);

    CHECK_EQ(net::readable_realm("caf\xC3\xA9"), std::string("caf\xC3\xA9"));
    CHECK_EQ(net::readable_realm("caf\xE9"), std::string("caf\xC3\xA9"));
}

void test_choice()
{
    auto const chosen = [](std::vector<net::Header> const& headers) {
        std::optional<net::HttpChallenge> const one = net::challenge_to_answer(headers);
        if (!one)
            return std::string("none");
        std::string const* const algorithm = one->parameter("algorithm");
        return one->scheme + (algorithm ? " " + *algorithm : "");
    };
    std::string const md5 = "Digest realm=\"r\", nonce=\"n\", algorithm=MD5, qop=\"auth\"";
    std::string const sha = "Digest realm=\"r\", nonce=\"n\", algorithm=SHA-256, qop=\"auth\"";
    CHECK_EQ(chosen({ { "WWW-Authenticate", "Basic realm=\"r\"" }, { "www-authenticate", md5 }, { "WWW-Authenticate", sha } }),
        std::string("digest SHA-256"));
    CHECK_EQ(chosen({ { "WWW-Authenticate", "Basic realm=\"r\", " + md5 } }), std::string("digest MD5"));
    CHECK_EQ(chosen({ { "WWW-Authenticate", "Negotiate, Bearer realm=\"r\"" } }), std::string("none"));
    CHECK_EQ(chosen({ { "WWW-Authenticate", "Digest realm=\"r\", nonce=\"n\", algorithm=SHA-512-256, Basic realm=\"r\"" } }), std::string("basic"));
    CHECK_EQ(chosen({ { "WWW-Authenticate", "Digest realm=\"r\", nonce=\"n\", qop=\"other\"" } }), std::string("none"));
    CHECK_EQ(chosen({ { "WWW-Authenticate", "Digest realm=\"r\"" } }), std::string("none"));
    CHECK_EQ(chosen({}), std::string("none"));
}

void test_answers()
{
    CHECK_EQ(net::basic_answer({ "Aladdin", "open sesame" }), std::string("Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ=="));
    CHECK_EQ(net::basic_answer({ "test", "123\xC2\xA3" }), std::string("Basic dGVzdDoxMjPCow=="));

    std::string const fields = "Digest realm=\"http-auth@example.org\", qop=\"auth, auth-int\", "
                               "nonce=\"7ypf/xlj9XXwfDPEoM4URrv/xwf94BcCAzFZH4GiTo0v\", opaque=\"FQhe/qaU925kfnzjCev0ciny7QMkPqMAFRtzCUYo5tdS\"";
    net::Credentials const mufasa { "Mufasa", "Circle of Life" };
    net::DigestOver const over { "GET", "/dir/index.html", nullptr, "f2/wE4q74E6zIJEtWaHKaf5wv/H5QzzpXusqGemxURZJ", 1 };
    std::string const md5 = net::digest_answer(challenge_of(fields + ", algorithm=MD5"), mufasa, over);
    CHECK(holds(md5, "response=\"8ca523f5e9506fed4657c9700eebdbec\""));
    CHECK(holds(md5, "username=\"Mufasa\"") && holds(md5, "uri=\"/dir/index.html\"") && holds(md5, "algorithm=MD5"));
    CHECK(holds(md5, "qop=auth, nc=00000001") && holds(md5, "opaque=\"FQhe/qaU925kfnzjCev0ciny7QMkPqMAFRtzCUYo5tdS\""));
    CHECK(holds(net::digest_answer(challenge_of(fields + ", algorithm=SHA-256"), mufasa, over),
        "response=\"753927fa0e85d155564e2e272a28d1802ca10daf4496794697cf8db5856cb6c1\""));
    CHECK(holds(net::digest_answer(challenge_of(fields + ", algorithm=SHA-256-sess"), mufasa, over), "response=\"2fd51b3a77ad75bad6afad6003e818d767133c46d9e2749e7f5232ae1ea3efd7\""));
    CHECK(holds(net::digest_answer(challenge_of(fields + ", algorithm=MD5-sess"), mufasa, over), "response=\"e783283f46242139c486a698fec7211d\""));
    std::string const hidden = net::digest_answer(challenge_of(fields + ", algorithm=SHA-256, userhash=true"), mufasa, over);
    CHECK(holds(hidden, "username=\"a947aad205e80e429958a387394944c6b496301e79f89d35a4cc23b6ee12b5b6\"") && holds(hidden, "userhash=true") && !holds(hidden, "Mufasa"));

    std::string const older = "Digest realm=\"testrealm@host.com\", nonce=\"dcd98b7102dd2f0e8b11d0f600bfb0c093\"";
    net::Credentials const capital { "Mufasa", "Circle Of Life" };
    CHECK(holds(net::digest_answer(challenge_of(older + ", qop=auth"), capital, { "GET", "/dir/index.html", nullptr, "0a4f113b", 1 }),
        "response=\"6629fae49393a05397450978507c4ef1\""));
    std::string const oldest = net::digest_answer(challenge_of(older), capital, { "GET", "/dir/index.html", nullptr, "0a4f113b", 1 });
    CHECK(holds(oldest, "response=\"670fd8c2df070c60b045671b8b24ff02\""));
    CHECK(!holds(oldest, "qop") && !holds(oldest, "cnonce"));
    std::string const sent = "name=value";
    std::vector<std::uint8_t> const body(sent.begin(), sent.end());
    std::string const whole = net::digest_answer(challenge_of(older + ", qop=\"auth-int\""), capital, { "POST", "/dir/index.html", &body, "0a4f113b", 10 });
    CHECK(holds(whole, "response=\"6e9b5994c3f341eded057b5c49836b21\"") && holds(whole, "qop=auth-int, nc=0000000a"));

    // Nothing a name or a realm holds ends the field.
    std::string const odd = net::digest_answer(challenge_of("Digest realm=\"r\", nonce=\"n\""), { "a\"b\r\nX: y", "p" }, over);
    CHECK(holds(odd, "username=\"a\\\"bX: y\"") && !holds(odd, "\n"));
}

void test_kept()
{
    net::SignIns kept;
    net::HttpChallenge const room = challenge_of("Basic realm=\"room\"");
    net::HttpChallenge const other = challenge_of("Basic realm=\"other\"");
    net::Credentials const me { "me", "secret" };
    net::Credentials const guest { "guest", "guest" };
    auto const ahead = [&](std::string_view within, std::string_view address) {
        std::optional<net::SignIns::Kept> const found = kept.ahead(within, url_of(address));
        return found ? found->credentials.username : std::string("none");
    };
    kept.remember("", url_of("https://site.test/a/b/page"), room, me);
    CHECK_EQ(ahead("", "https://site.test/a/b/next?x=/"), std::string("me"));
    CHECK_EQ(ahead("", "https://site.test/a/b/c/deep"), std::string("me"));
    CHECK_EQ(ahead("", "https://site.test/a/page"), std::string("none"));
    CHECK_EQ(ahead("", "https://site.test/a/bc/page"), std::string("none"));
    // Another origin, or the same one inside another site's page, has none.
    CHECK_EQ(ahead("", "http://site.test/a/b/page"), std::string("none"));
    CHECK_EQ(ahead("", "https://site.test:8443/a/b/page"), std::string("none"));
    CHECK_EQ(ahead("", "https://www.site.test/a/b/page"), std::string("none"));
    CHECK_EQ(ahead("elsewhere.test", "https://site.test/a/b/page"), std::string("none"));
    CHECK(!kept.known("elsewhere.test", url_of("https://site.test/a/b/page"), room));
    // A socket is of the origin of the page it would be.
    CHECK_EQ(ahead("", "wss://site.test/a/b/socket"), std::string("me"));
    // The realm is known wherever it is asked for, and another is not.
    CHECK(kept.known("", url_of("https://site.test/z"), room).has_value());
    CHECK(!kept.known("", url_of("https://site.test/a/b/page"), other));
    // The closest folder's is what is sent.
    kept.remember("", url_of("https://site.test/a/b/c/"), other, guest);
    CHECK_EQ(ahead("", "https://site.test/a/b/c/page"), std::string("guest"));
    CHECK_EQ(ahead("", "https://site.test/a/b/page"), std::string("me"));
    // Refused: gone, unless what is there is not what was refused.
    kept.forget("", url_of("https://site.test/a/b/page"), room, guest);
    CHECK_EQ(ahead("", "https://site.test/a/b/page"), std::string("me"));
    kept.forget("", url_of("https://site.test/a/b/page"), room, me);
    CHECK_EQ(ahead("", "https://site.test/a/b/page"), std::string("none"));
    CHECK_EQ(kept.next_count("n"), 1u);
    CHECK_EQ(kept.next_count("n"), 2u);
    CHECK_EQ(kept.next_count("m"), 1u);
    CHECK_EQ(kept.clear_host("nowhere.test"), std::size_t { 0 });
    CHECK_EQ(kept.clear_host("site.test"), std::size_t { 1 });
    kept.remember("", url_of("https://site.test/"), room, me);
    CHECK_EQ(kept.clear_since(0), std::size_t { 1 });
    CHECK_EQ(ahead("", "https://site.test/"), std::string("none"));
}

bool send_text(platform::TcpSocket& socket, std::string_view text)
{
    return socket.send_all(reinterpret_cast<std::uint8_t const*>(text.data()), text.size());
}

struct Asked {
    std::string line; // "GET /path"
    std::string authorization;
    std::string body;
};

// A server on loopback that answers one request a connection, and keeps
// what it was asked.
class Server {
public:
    explicit Server(std::function<std::string(Asked const&)> answer)
        : m_listener(platform::TcpListener::listen_loopback())
        , m_answer(std::move(answer))
    {
        if (m_listener)
            m_thread = std::thread([this] { run(); });
    }
    ~Server()
    {
        m_stop = true;
        if (m_listener) {
            if (auto poke = platform::TcpSocket::connect("127.0.0.1", m_listener->port()))
                poke->close();
        }
        if (m_thread.joinable())
            m_thread.join();
    }
    std::string address(std::string_view path, std::string_view who = {}) const
    {
        return "http://" + std::string(who) + "127.0.0.1:" + std::to_string(m_listener ? m_listener->port() : 0) + std::string(path);
    }
    std::vector<Asked> take()
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return std::exchange(m_asked, {});
    }

private:
    void run()
    {
        while (true) {
            std::optional<platform::TcpSocket> client = m_listener->accept();
            if (!client || m_stop)
                return;
            std::string head;
            std::uint8_t byte = 0;
            while (!head.ends_with("\r\n\r\n") && client->receive(&byte, 1) > 0)
                head.push_back(static_cast<char>(byte));
            if (!head.ends_with("\r\n\r\n"))
                continue;
            auto const field = [&](std::string_view name) {
                std::size_t const at = head.find("\r\n" + std::string(name) + ": ");
                if (at == std::string::npos)
                    return std::string();
                std::size_t const from = at + name.size() + 4;
                return head.substr(from, head.find("\r\n", from) - from);
            };
            Asked asked;
            asked.line = head.substr(0, head.find(" HTTP/"));
            asked.authorization = field("Authorization");
            std::string const length = field("Content-Length");
            for (std::size_t left = length.empty() ? 0 : std::stoul(length); left > 0 && client->receive(&byte, 1) > 0; --left)
                asked.body.push_back(static_cast<char>(byte));
            {
                std::lock_guard<std::mutex> const lock(m_mutex);
                m_asked.push_back(asked);
            }
            send_text(*client, m_answer(asked));
        }
    }

    std::optional<platform::TcpListener> m_listener;
    std::function<std::string(Asked const&)> m_answer;
    std::thread m_thread;
    std::mutex m_mutex;
    std::vector<Asked> m_asked;
    std::atomic<bool> m_stop = false;
};

std::string response(std::string_view status, std::string_view fields, std::string_view body)
{
    return "HTTP/1.1 " + std::string(status) + "\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size())
        + "\r\nConnection: close\r\n" + std::string(fields) + "\r\n" + std::string(body);
}

// How a test signs in: what is answered to each question in turn, and what
// the questions were.
struct Reader {
    net::SignIns kept;
    std::vector<net::SignInAnswer> answers;
    std::vector<std::string> questions;

    std::shared_ptr<net::SignInWays const> ways(std::string page_site = {})
    {
        auto made = std::make_shared<net::SignInWays>();
        made->kept = &kept;
        made->page_site = std::move(page_site);
        made->ask = [this](net::SignInQuestion const& question) {
            questions.push_back(question.challenge.scheme + " " + question.challenge.realm()
                + (question.refused ? " not " + question.refused->username + ":" + question.refused->password : ""));
            if (answers.empty())
                return net::SignInAnswer {};
            net::SignInAnswer next = std::move(answers.front());
            answers.erase(answers.begin());
            return next;
        };
        return made;
    }
    std::string asked()
    {
        std::string all;
        for (std::string const& one : questions)
            all += (all.empty() ? "" : " | ") + one;
        questions.clear();
        return all;
    }
};

net::SignInAnswer with(std::string username, std::string password)
{
    return { net::Credentials { std::move(username), std::move(password) }, std::nullopt };
}

std::string fetched(std::string const& address, net::FetchOptions const& options)
{
    net::FetchResult const result = net::fetch(url_of(address), options);
    if (!result.response)
        return "error: " + result.error;
    return std::to_string(result.response->status) + " " + std::string(result.response->body.begin(), result.response->body.end());
}

std::string sent(std::vector<Asked> const& asked)
{
    std::string all;
    for (Asked const& one : asked)
        all += (all.empty() ? "" : " | ") + one.line + (one.authorization.empty() ? "" : " +" + one.authorization) + (one.body.empty() ? "" : " =" + one.body);
    return all;
}

// "me:secret", as the server wants it.
constexpr std::string_view good = "Basic bWU6c2VjcmV0";

void test_basic_fetches()
{
    Server server([](Asked const& asked) {
        return asked.authorization == good ? response("200 OK", "", "inside")
                                           : response("401 Unauthorized", "WWW-Authenticate: Basic realm=\"room\"\r\n", "outside");
    });
    Reader reader;
    net::FetchOptions options;

    // With no way to sign in, a 401 is a response like any other.
    CHECK_EQ(fetched(server.address("/a/one"), options), std::string("401 outside"));
    CHECK_EQ(server.take().size(), std::size_t { 1 });

    options.sign_in = reader.ways();
    // Nobody signs in: the page the server sent with it is what there is.
    CHECK_EQ(fetched(server.address("/a/one"), options), std::string("401 outside"));
    CHECK_EQ(reader.asked(), std::string("basic room"));
    CHECK_EQ(sent(server.take()), std::string("GET /a/one"));

    // Wrong at first, then right, and the question says what was refused.
    reader.answers = { with("me", "wrong"), with("me", "secret") };
    CHECK_EQ(fetched(server.address("/a/one"), options), std::string("200 inside"));
    CHECK_EQ(reader.asked(), std::string("basic room | basic room not me:wrong"));
    CHECK_EQ(server.take().size(), std::size_t { 3 });

    // In the same folder it goes along at once; elsewhere once it is asked
    // for, and nobody is asked again.
    CHECK_EQ(fetched(server.address("/a/two"), options), std::string("200 inside"));
    CHECK_EQ(sent(server.take()), "GET /a/two +" + std::string(good));
    CHECK_EQ(fetched(server.address("/b/three"), options), std::string("200 inside"));
    CHECK_EQ(sent(server.take()), "GET /b/three | GET /b/three +" + std::string(good));
    CHECK_EQ(reader.asked(), std::string());

    // Inside another site's page none of it is known.
    options.sign_in = reader.ways("elsewhere.test");
    CHECK_EQ(fetched(server.address("/a/two"), options), std::string("401 outside"));
    CHECK_EQ(sent(server.take()), std::string("GET /a/two"));
    CHECK_EQ(reader.asked(), std::string("basic room"));

    // Inside a page of its own site it is.
    options.sign_in = reader.ways(net::registrable_domain("127.0.0.1"));
    CHECK_EQ(fetched(server.address("/a/two"), options), std::string("200 inside"));
    CHECK_EQ(sent(server.take()), "GET /a/two +" + std::string(good));

    // A form's body goes with each try.
    Reader fresh;
    fresh.answers = { with("me", "secret") };
    options.sign_in = fresh.ways();
    options.method = "POST";
    options.body = { 'x', '=', '1' };
    CHECK_EQ(fetched(server.address("/a/form"), options), std::string("200 inside"));
    CHECK_EQ(sent(server.take()), "POST /a/form =x=1 | POST /a/form +" + std::string(good) + " =x=1");
    options.method.clear();
    options.body.clear();

    // Whoever is asked may end the request.
    Reader refusing;
    refusing.answers = { { std::nullopt, "called off" } };
    options.sign_in = refusing.ways();
    CHECK_EQ(fetched(server.address("/a/one"), options), std::string("error: called off"));
    CHECK_EQ(server.take().size(), std::size_t { 1 });

    // A password that is always wrong is not asked for without end.
    Reader stubborn;
    stubborn.answers.assign(100, with("me", "wrong"));
    options.sign_in = stubborn.ways();
    CHECK_EQ(fetched(server.address("/a/one"), options), std::string("401 outside"));
    CHECK(server.take().size() <= 25);
}

void test_own_credentials()
{
    Server server([](Asked const& asked) {
        return asked.authorization == good ? response("200 OK", "", "inside")
                                           : response("401 Unauthorized", "WWW-Authenticate: Basic realm=\"room\"\r\n", "outside");
    });
    // The address's own are sent once the server asks, and before anybody is.
    Reader reader;
    net::FetchOptions options;
    options.sign_in = reader.ways();
    CHECK_EQ(fetched(server.address("/", "me:%73ecret@"), options), std::string("200 inside"));
    CHECK_EQ(sent(server.take()), "GET / | GET / +" + std::string(good));
    CHECK_EQ(reader.asked(), std::string());

    Reader other;
    options.sign_in = other.ways();
    CHECK_EQ(fetched(server.address("/", "me:wrong@"), options), std::string("401 outside"));
    CHECK_EQ(server.take().size(), std::size_t { 2 });
    CHECK_EQ(other.asked(), std::string("basic room not me:wrong"));

    // A script's own Authorization is what goes, and its 401 is its own.
    options.sign_in = reader.ways();
    options.headers = { { "Authorization", "Bearer mine" } };
    CHECK_EQ(fetched(server.address("/"), options), std::string("401 outside"));
    CHECK_EQ(sent(server.take()), std::string("GET / +Bearer mine"));
    CHECK_EQ(reader.asked(), std::string());
}

void test_redirects()
{
    Server far([](Asked const& asked) { return response("200 OK", "", asked.authorization.empty() ? "bare" : "with"); });
    std::string const away = far.address("/there");
    Server near([&away](Asked const& asked) {
        if (asked.line == "GET /away")
            return response("302 Found", "Location: " + away + "\r\n", "");
        if (asked.line == "GET /near")
            return response("302 Found", "Location: /here\r\n", "");
        return response("200 OK", "", asked.authorization.empty() ? "bare" : "with");
    });
    net::FetchOptions options;
    options.headers = { { "Authorization", "Bearer mine" } };
    CHECK_EQ(fetched(near.address("/near"), options), std::string("200 with"));
    CHECK_EQ(fetched(near.address("/away"), options), std::string("200 bare"));

    // What was signed in with for one origin does not go to the next.
    Reader reader;
    reader.kept.remember("", url_of(near.address("/")), challenge_of("Basic realm=\"room\""), { "me", "secret" });
    net::FetchOptions signing;
    signing.sign_in = reader.ways();
    CHECK_EQ(fetched(near.address("/near"), signing), std::string("200 with"));
    CHECK_EQ(fetched(near.address("/away"), signing), std::string("200 bare"));
}

void test_digest_fetches()
{
    // The nonce is good for two requests, and then stale.
    std::atomic<int> nonce = 1;
    std::atomic<int> uses = 0;
    Server server([&](Asked const& asked) {
        std::string const now = "n" + std::to_string(nonce.load());
        std::string const ask = "WWW-Authenticate: Digest realm=\"room\", qop=\"auth\", algorithm=SHA-256, nonce=\"";
        if (!holds(asked.authorization, "username=\"me\""))
            return response("401 Unauthorized", ask + now + "\"\r\n", "outside");
        if (!holds(asked.authorization, "nonce=\"" + now + "\"") || uses == 2) {
            ++nonce;
            uses = 0;
            return response("401 Unauthorized", ask + "n" + std::to_string(nonce.load()) + "\", stale=true\r\n", "outside");
        }
        ++uses;
        return response("200 OK", "", holds(asked.authorization, "nc=0000000" + std::to_string(uses.load())) ? "inside" : "miscounted");
    });
    Reader reader;
    reader.answers = { with("me", "secret") };
    net::FetchOptions options;
    options.sign_in = reader.ways();
    CHECK_EQ(fetched(server.address("/one?q=1"), options), std::string("200 inside"));
    std::vector<Asked> const first = server.take();
    CHECK(first.size() == 2 && holds(first[1].authorization, "uri=\"/one?q=1\""));
    CHECK_EQ(fetched(server.address("/two"), options), std::string("200 inside"));
    CHECK_EQ(server.take().size(), std::size_t { 1 });
    // Too old: the new one is taken up, and nobody is asked.
    CHECK_EQ(fetched(server.address("/three"), options), std::string("200 inside"));
    CHECK_EQ(server.take().size(), std::size_t { 2 });
    CHECK_EQ(reader.asked(), std::string("digest room"));
}

// A download is given the file, and never the page that asks for signing in.
void test_sink()
{
    struct Kept final : net::BodySink {
        std::string text;
        int offered = 0;
        void request(net::Url const&) override { }
        bool accepts(int, std::vector<net::Header> const&) override
        {
            ++offered;
            return true;
        }
        bool write(std::uint8_t const* data, std::size_t size) override
        {
            text.append(reinterpret_cast<char const*>(data), size);
            return true;
        }
        void end(bool) override { }
    };
    Server server([](Asked const& asked) {
        return asked.authorization == good ? response("200 OK", "", "the file")
                                           : response("401 Unauthorized", "WWW-Authenticate: Basic realm=\"room\"\r\n", "outside");
    });
    Reader reader;
    reader.answers = { with("me", "secret") };
    auto const sink = std::make_shared<Kept>();
    net::FetchOptions options;
    options.sign_in = reader.ways();
    options.sink = sink;
    net::FetchResult const result = net::fetch(url_of(server.address("/file")), options);
    CHECK(result.response && result.response->status == 200);
    CHECK_EQ(sink->text, std::string("the file"));
    CHECK_EQ(sink->offered, 1);
}

}

int main()
{
    test_parsing();
    test_choice();
    test_answers();
    test_kept();
    test_basic_fetches();
    test_own_credentials();
    test_redirects();
    test_digest_fetches();
    test_sink();
    return sashfold::test::report("http auth");
}
