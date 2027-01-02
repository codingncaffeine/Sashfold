// What a page loads, asked of the window's side with messages
// (ui/LoaderDoor.h): each way of the loader's brings what it would have
// without the door, the page has its say where it had it, and bytes that are
// not right do nothing.

#include "Test.h"
#include "ui/LoaderDoor.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

using namespace sashfold;
using namespace sashfold::ui;

namespace {

net::Url at(std::string const& address) { return net::parse_url(address).value_or(net::Url {}); }

net::FetchResult answer(std::string const& text, net::Url const& from = at("https://site.test/came"))
{
    net::FetchResponse response;
    response.status = 200;
    response.body.assign(text.begin(), text.end());
    response.headers = { { "Content-Type", "text/plain" }, { "Set-Cookie", "secret=1" } };
    response.sent_headers = { { "Cookie", "secret=1" } };
    response.final_url = from;
    return { std::move(response), {} };
}

net::ResourceRequest by(std::string method)
{
    net::ResourceRequest request;
    request.method = std::move(method);
    return request;
}

std::string text_of(net::FetchResult const& result)
{
    return result.response ? std::string(result.response->body.begin(), result.response->body.end()) : "error: " + result.error;
}

template<typename Condition> bool soon(Condition const& condition)
{
    for (int wait = 0; wait < 1000 && !condition(); ++wait)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return condition();
}

// The window's loader, which answers by itself and notes what it was asked.
class TheirLoader final : public Loader {
public:
    net::FetchResult load(net::Url const& url, std::string const& referrer, bool bypass, std::string_view container) override
    {
        note(container);
        if (url.host == "led.test") {
            net::FetchResult led { std::nullopt, "refused there" };
            led.failed_at = at("https://end.test/");
            return led;
        }
        if (url.host.starts_with("down"))
            return { std::nullopt, "no " + url.host };
        return answer("document " + url.serialize_path() + " " + referrer + (bypass ? " afresh" : ""));
    }
    net::FetchResult load_subresource(net::Url const& url, net::Url const& first_party, std::string const&, net::ResourceKind kind,
        net::RequestGuard const& guard, std::string_view container) override
    {
        note(container);
        if (guard.refusal) {
            if (std::optional<std::string> why = guard.refusal(url, false))
                return { std::nullopt, *why };
        }
        std::string const path = url.serialize_path();
        if (path == "/slow") {
            std::atomic<bool> stopped { false };
            net::Stopper::Cut const cut(net::current_request_owner().stop, [&] { stopped = true; });
            slow = true;
            return soon([&] { return stopped.load(); }) ? net::FetchResult { std::nullopt, net::aborted } : answer("nobody stopped it");
        }
        if (path == "/signs-in") {
            net::FetchPool::Aside const aside;
            return soon([&] { return signed_in.load(); }) ? answer("signed in") : answer("the page never let go of its turn");
        }
        net::FetchResult result = answer((kind == net::ResourceKind::Image ? "picture for " : "other for ") + first_party.host);
        if (guard.response_refusal) {
            if (std::optional<std::string> why = guard.response_refusal(result.response->final_url, result.response->headers))
                return { std::nullopt, *why };
        }
        return result;
    }
    net::FetchResult load_frame(net::Url const&, net::Url const&, std::string const&, net::RequestGuard const&, std::string_view,
        std::shared_ptr<net::BodySink> sink) override
    {
        if (!sink)
            return answer("no sink");
        std::vector<net::Header> const headers { { "Content-Disposition", "attachment" } };
        if (!sink->accepts(200, headers))
            return answer("not taken");
        sink->write(nullptr, 0);
        sink->end(true);
        return { std::nullopt, "a file" };
    }
    std::shared_ptr<net::FetchTicket> prefetch(net::Url const&, net::Url const&, std::string const&, net::ResourceKind, std::string_view,
        std::function<void(net::FetchResult const&)> arrived) override
    {
        return pool.submit([this, arrived = std::move(arrived)] {
            soon([&] { return may_arrive.load(); });
            net::FetchResult result = answer("ahead");
            if (arrived)
                arrived(result);
            return result;
        });
    }
    std::shared_ptr<net::FetchTicket> load_ahead_into(net::Url const& url, std::string const&, bool, std::string_view, std::shared_ptr<net::BodyTap> tap,
        std::shared_ptr<net::BodySink>) override
    {
        if (fetches_where_asked)
            return nullptr;
        return pool.submit([url, tap] {
            if (tap) {
                std::uint8_t const piece[] = { 'a', 'b' };
                tap->request(url);
                tap->begin("gzip", { "default-src 'none'" });
                tap->append(piece, 2);
                tap->append(piece, 1);
                tap->end();
            }
            return answer("arrived", url);
        });
    }
    net::FetchResult load_resource(net::Url const&, net::Url const&, std::string const&, net::ResourceRequest const& request, net::RequestGuard const&,
        std::string_view) override
    {
        if (request.preflight) {
            if (std::optional<std::string> why = request.preflight_refusal(answer(request.preflight->method)))
                return { std::nullopt, *why };
        }
        tab = net::current_request_owner().tab;
        document = net::current_request_owner().document;
        return answer(request.method + " " + std::string(request.body.begin(), request.body.end()));
    }
    bool load_resource_in_background(net::Url const& url, net::Url const& first_party, std::string const& referrer, net::ResourceRequest const& request,
        net::RequestGuard const& guard, std::string_view container, std::function<void(net::FetchResult const&)> done) override
    {
        pool.submit([=, this, held = std::string(container)] {
            done(request.preflight && !request.preflight_refusal ? net::FetchResult { std::nullopt, "nobody judges it" }
                                                                : load_resource(url, first_party, referrer, request, guard, held));
            return net::FetchResult {};
        });
        return true;
    }
    std::shared_ptr<net::WebSocket> open_websocket(net::WebSocket::Request, net::WebSocket::Events, net::Url const&, net::RequestGuard const& guard,
        std::string& refused, std::string_view) override
    {
        refused = guard.refusal ? guard.refusal(at("wss://site.test/"), false).value_or("no sockets here") : "nobody was asked";
        return nullptr;
    }

    void note(std::string_view container)
    {
        std::lock_guard<std::mutex> const lock(mutex);
        asked_for = container;
    }
    std::string noted()
    {
        std::lock_guard<std::mutex> const lock(mutex);
        return asked_for;
    }
    std::mutex mutex;
    std::string asked_for;
    std::atomic<bool> slow { false };
    std::atomic<bool> signed_in { false };
    std::atomic<bool> may_arrive { false };
    std::atomic<bool> fetches_where_asked { false };
    std::atomic<std::int64_t> tab { 0 };
    std::string document;
    net::FetchPool pool { 2 };
};

class SavingSink final : public net::BodySink {
public:
    explicit SavingSink(std::function<void(std::uint64_t, std::string)> told)
        : m_told(std::move(told))
    {
    }
    bool accepts(int, std::vector<net::Header> const&) override
    {
        m_told(42, "file.zip");
        return true;
    }
    bool write(std::uint8_t const*, std::size_t) override { return true; }
    void end(bool) override { }

private:
    std::function<void(std::uint64_t, std::string)> m_told;
};

struct Both {
    TheirLoader theirs;
    std::shared_ptr<loading::Errands> errands = std::make_shared<loading::Errands>();
    std::atomic<int> woken { 0 };
    std::shared_ptr<Loader> page;
    Both()
    {
        loading::Desk::Of whose;
        whose.container = "Work";
        whose.tab = 7;
        whose.save = [](std::string const&, std::function<void(std::uint64_t, std::string)> taken) { return std::make_shared<SavingSink>(std::move(taken)); };
        page = loading::asking_loader(theirs, errands, std::move(whose), [this] { ++woken; });
    }
    ~Both()
    {
        page.reset();
        errands->close();
    }
};

void each_way_brings_what_it_brought()
{
    Both both;
    net::Url const site = at("https://site.test/");
    net::FetchResult const document = both.page->load(at("https://site.test/a"), "https://from.test/", true, "Another");
    CHECK_EQ(text_of(document), std::string("document /a https://from.test/ afresh"));
    // Whose container it is, no page says.
    CHECK_EQ(both.theirs.noted(), std::string("Work"));
    CHECK(document.response && document.response->headers.size() == 1 && document.response->sent_headers.empty());
    CHECK(document.response && document.response->final_url.serialize() == "https://site.test/came");
    CHECK_EQ(text_of(both.page->load_subresource(at("https://site.test/p.png"), site, "", net::ResourceKind::Image, {}, {})),
        std::string("picture for site.test"));
    // A body as it arrives, and the wake once it is whole.
    auto const tap = std::make_shared<net::BodyTap>();
    std::shared_ptr<net::FetchTicket> const ticket = both.page->load_ahead(at("https://site.test/b"), "", false, {}, tap);
    CHECK(ticket && soon([&] { return ticket->done() && both.woken > 0; }));
    CHECK(ticket && text_of(ticket->take()) == "arrived");
    net::BodyTap::Snapshot const seen = tap->snapshot();
    CHECK_EQ(seen.raw.size(), std::size_t { 3 });
    CHECK(seen.encoding == "gzip" && seen.policies.size() == 1 && seen.url.serialize() == "https://site.test/b");
    // A loader that fetches where it is asked is waited for elsewhere.
    both.theirs.fetches_where_asked = true;
    std::shared_ptr<net::FetchTicket> const whole = both.page->load_ahead(at("https://site.test/c"), "", false, {}, nullptr);
    CHECK(whole && text_of(whole->take()) == "document /c ");
}

void a_prefetch_is_on_its_way_until_it_has_come()
{
    Both both;
    net::Url const picture = at("https://site.test/p.png");
    std::atomic<bool> looked { false };
    std::shared_ptr<net::FetchTicket> const ticket = both.page->prefetch(picture, at("https://site.test/"), "", net::ResourceKind::Image, {},
        [&](net::FetchResult const& result) { looked = text_of(result) == "ahead"; });
    CHECK(ticket && both.page->ahead_pending(picture, net::ResourceKind::Image));
    CHECK(!both.page->ahead_pending(picture, net::ResourceKind::Font));
    CHECK(both.page->prefetch(picture, at("https://site.test/"), "", net::ResourceKind::Image) == ticket);
    both.theirs.may_arrive = true;
    CHECK(ticket && soon([&] { return ticket->done(); }));
    CHECK(looked.load());
    CHECK(!both.page->ahead_pending(picture, net::ResourceKind::Image));
}

void the_page_has_its_say()
{
    Both both;
    net::Url const site = at("https://site.test/");
    net::RequestGuard guard;
    guard.refusal = [](net::Url const& url, bool) { return url.serialize_path() == "/no" ? std::optional<std::string>("its policy") : std::nullopt; };
    CHECK_EQ(text_of(both.page->load_subresource(at("https://site.test/no"), site, "", net::ResourceKind::Script, guard, {})), std::string("error: its policy"));
    CHECK_EQ(text_of(both.page->load_subresource(at("https://site.test/yes"), site, "", net::ResourceKind::Script, guard, {})), std::string("other for site.test"));
    guard.response_refusal = [](net::Url const&, std::vector<net::Header> const& headers) -> std::optional<std::string> {
        return net::find_header(headers, "content-type") ? std::optional<std::string>("its embedder") : std::nullopt;
    };
    CHECK_EQ(text_of(both.page->load_subresource(at("https://site.test/yes"), site, "", net::ResourceKind::Script, guard, {})), std::string("error: its embedder"));
    // A request of a script's, whose preflight the page judges.
    net::ResourceRequest request;
    request.method = "PUT";
    request.body = { 'x' };
    request.preflight = std::make_shared<net::ResourceRequest const>(by("OPTIONS"));
    request.preflight_refusal = [](net::FetchResult const& result) { return text_of(result) == "OPTIONS" ? std::nullopt : std::optional<std::string>("odd"); };
    {
        net::RequestOwner owner;
        owner.tab = 99; // which is not its to say
        owner.document = "D1";
        net::RequestOwnerScope const asking(owner);
        CHECK_EQ(text_of(both.page->load_resource(at("https://other.test/"), site, "", request)), std::string("PUT x"));
    }
    CHECK_EQ(both.theirs.tab.load(), std::int64_t { 7 });
    CHECK_EQ(both.theirs.document, std::string("D1"));
    request.preflight_refusal = [](net::FetchResult const&) { return std::optional<std::string>("not allowed"); };
    CHECK_EQ(text_of(both.page->load_resource(at("https://other.test/"), site, "", request)), std::string("error: not allowed"));
    // In the background too, as fetch() has it.
    std::atomic<bool> judged { false };
    CHECK(both.page->load_resource_in_background(at("https://other.test/"), site, "", request, {}, {},
        [&](net::FetchResult const& result) { judged = text_of(result) == "error: not allowed"; }));
    CHECK(soon([&] { return judged.load(); }));
    // And a socket that may not go says so, and is closed.
    std::mutex mutex;
    std::string said;
    std::atomic<int> closed { 0 };
    net::WebSocket::Events events;
    events.failed = [&](std::string const& why) {
        std::lock_guard<std::mutex> const lock(mutex);
        said = why;
    };
    events.closed = [&](int code, std::string, bool) { closed = code; };
    guard.refusal = [](net::Url const&, bool) { return std::optional<std::string>("connect-src"); };
    std::string refused;
    std::shared_ptr<net::WebSocket> const socket = both.page->open_websocket({ at("wss://site.test/"), {}, "", "", "" }, events, site, guard, refused);
    CHECK(socket && !socket->send(false, {}));
    CHECK(soon([&] { return closed == 1006; }));
    std::lock_guard<std::mutex> const lock(mutex);
    CHECK_EQ(said, std::string("connect-src"));
}

void a_request_ends_with_what_it_is_for()
{
    Both both;
    net::Url const site = at("https://site.test/");
    auto const load = [&](std::shared_ptr<net::Stopper> const& stop) {
        net::RequestOwner owner;
        owner.stop = stop;
        net::RequestOwnerScope const asking(owner);
        return text_of(both.page->load_subresource(at("https://site.test/slow"), site, "", net::ResourceKind::Script, {}, {}));
    };
    auto const stopper = std::make_shared<net::Stopper>();
    // The reader stops the page, which stays; then it goes.
    for (bool const for_good : { false, true }) {
        both.theirs.slow = false;
        std::thread ends([&] {
            soon([&] { return both.theirs.slow.load(); });
            for_good ? stopper->stop() : stopper->stop_what_runs();
        });
        CHECK_EQ(load(stopper), std::string("error: aborted"));
        ends.join();
    }
    // What is asked for once it is gone ends as it begins.
    CHECK_EQ(load(stopper), std::string("error: aborted"));
    // So does what is under way when the page's loader goes.
    both.theirs.slow = false;
    std::atomic<bool> told { false };
    {
        net::RequestOwner owner;
        owner.stop = std::make_shared<net::Stopper>();
        net::RequestOwnerScope const asking(owner);
        both.page->fetch_in_background(at("https://site.test/slow"), site, "", net::ResourceKind::Image, {}, [&](net::FetchResult const&) { told = true; });
    }
    CHECK(soon([&] { return both.theirs.slow.load(); }));
    both.page.reset();
    both.errands->close(); // which waits for it
    CHECK(!told.load());
}

void a_file_is_saved_on_the_other_side()
{
    Both both;
    net::Url const site = at("https://site.test/");
    auto const taken = std::make_shared<loading::TakenFile>();
    net::FetchResult const result
        = both.page->load_frame(at("https://site.test/f"), site, "", {}, {}, std::make_shared<loading::SavedThere>(taken));
    CHECK(!result.response);
    CHECK_EQ(taken->download(), std::uint64_t { 42 });
    CHECK_EQ(taken->name(), std::string("file.zip"));
    CHECK_EQ(text_of(both.page->load_frame(at("https://site.test/f"), site, "", {}, {}, std::make_shared<loading::RefusingSink>())), std::string("error: a file"));
}

// The reader is asked to sign in, and the page's thread lets go of its turn.
void a_wait_for_the_reader_gives_up_the_turn()
{
    Both both;
    std::atomic<int> turns { 0 };
    net::set_thread_turn(
        [&] {
            ++turns;
            both.theirs.signed_in = true;
        },
        [&] { ++turns; });
    CHECK_EQ(text_of(both.page->load_subresource(at("https://site.test/signs-in"), at("https://site.test/"), "", net::ResourceKind::Script, {}, {})),
        std::string("signed in"));
    net::set_thread_turn(nullptr, nullptr);
    CHECK_EQ(turns.load(), 2);
}

// Many at once, from several threads: none is lost or mixed up.
void many_at_once()
{
    Both both;
    std::atomic<int> wrong { 0 };
    std::vector<std::thread> threads;
    for (int thread = 0; thread < 8; ++thread) {
        threads.emplace_back([&, thread] {
            for (int i = 0; i < 200; ++i) {
                std::string const path = "/" + std::to_string(thread) + "-" + std::to_string(i);
                if (text_of(both.page->load(at("https://site.test" + path), "", false)) != "document " + path + " ")
                    ++wrong;
            }
        });
    }
    for (std::thread& thread : threads)
        thread.join();
    CHECK_EQ(wrong.load(), 0);
    auto const began = std::chrono::steady_clock::now();
    for (int i = 0; i < 1000; ++i)
        both.page->load(at("https://site.test/"), "", false);
    std::cout << "a load there and back: " << std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - began).count() / 1000 << " us\n";
}

void what_makes_no_sense_is_refused()
{
    loading::Begin begin;
    begin.number = 3;
    begin.url.is = at("https://site.test/a?b#c");
    begin.kind.is = net::ResourceKind::Font;
    begin.form = net::PostedForm { "text/plain", { 1, 2 }, "https://site.test" };
    begin.request = loading::Request { by("PUT") };
    begin.guard.client = loading::Place { at("https://frame.test/") };
    std::vector<std::uint8_t> const bytes = loading::encode(loading::Ask { begin });
    std::optional<loading::Ask> const read = loading::decode_ask(bytes.data(), bytes.size());
    CHECK(read && loading::encode(*read) == bytes);
    for (std::size_t size = 0; size < bytes.size(); ++size)
        CHECK(!loading::decode_ask(bytes.data(), size));
    std::vector<std::uint8_t> longer = bytes;
    longer.push_back(0);
    CHECK(!loading::decode_ask(longer.data(), longer.size()));
    begin.kind.is = static_cast<net::ResourceKind>(3); // two kinds at once
    std::vector<std::uint8_t> const odd = loading::encode(loading::Ask { begin });
    CHECK(!loading::decode_ask(odd.data(), odd.size()));
    // Every byte of it turned around is read, or refused, and never worse.
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        std::vector<std::uint8_t> turned = bytes;
        turned[i] = static_cast<std::uint8_t>(~turned[i]);
        (void)loading::decode_ask(turned.data(), turned.size());
        (void)loading::decode_tell(turned.data(), turned.size());
    }
    // And a desk that is told of things there are not goes on.
    TheirLoader theirs;
    auto const errands = std::make_shared<loading::Errands>();
    std::atomic<int> told { 0 };
    auto const desk = std::make_shared<loading::Desk>(theirs, errands, loading::Desk::Of {}, [&](std::vector<std::uint8_t>) { ++told; });
    desk->hear({});
    desk->hear({ 0xff, 1, 2 });
    desk->hear(loading::encode(loading::Ask { loading::Stop { 5 } }));
    desk->hear(loading::encode(loading::Ask { loading::Judged { 5, std::nullopt } }));
    desk->hear(loading::encode(loading::Ask { loading::SendOnSocket { 5, false, { 1 } } }));
    desk->hear(loading::encode(loading::Ask { loading::CloseSocket { 5, 1000, "" } }));
    desk->hear(loading::encode(loading::Ask { loading::AbortSocket { 5 } }));
    desk->hear(loading::encode(loading::Ask { loading::TookFromSocket { 5, ~std::uint64_t { 0 } } }));
    CHECK_EQ(told.load(), 0);
    loading::Begin plain;
    plain.number = 1;
    desk->hear(loading::encode(loading::Ask { plain }));
    CHECK(soon([&] { return told == 1; }));
    errands->close();
    desk->hear(loading::encode(loading::Ask { plain })); // too late: it is told so
    CHECK_EQ(told.load(), 2);
}

}

// What the window warns of is what it saw fail itself, and not what a page says.
void the_window_knows_what_failed()
{
    TheirLoader theirs;
    theirs.fetches_where_asked = true;
    auto const failures = std::make_shared<loading::Failures>();
    loading::Desk::Of of;
    of.failures = failures;
    std::shared_ptr<Loader> const loader = loading::asking_loader(theirs, std::make_shared<loading::Errands>(), std::move(of), nullptr);
    loader->load(at("https://down.test/a"), "", false, "");
    loader->load(at("https://up.test/"), "", false, "");
    loader->load(at("https://led.test/"), "", false, "");
    CHECK(failures->of("down.test") == std::optional<std::string>("no down.test"));
    CHECK(!failures->of("up.test") && !failures->of("led.test"));
    CHECK(failures->of("end.test") == std::optional<std::string>("refused there")); // where it was led to
    for (int i = 0; i < 20; ++i)
        loader->load(at("https://down" + std::to_string(i) + ".test/"), "", false, "");
    CHECK(!failures->of("down.test") && failures->of("down19.test")); // the last ones are kept, not all
}

// A page that says it is a file of the reader's is given none.
void a_file_is_the_readers_to_open()
{
    TheirLoader theirs;
    theirs.fetches_where_asked = true;
    auto const opened = std::make_shared<std::atomic<bool>>(false);
    loading::Desk::Of of;
    of.reads_files = opened;
    std::shared_ptr<Loader> const loader = loading::asking_loader(theirs, std::make_shared<loading::Errands>(), std::move(of), nullptr);
    net::Url const mine = at("file:///home/reader/letter.txt");
    CHECK(!loader->load(mine, "", false, "").response);
    CHECK(!loader->load_subresource(mine, mine, "", net::ResourceKind::Image, {}, "").response);
    CHECK(!loader->load_resource(mine, mine, "", by("GET"), {}, "").response);
    CHECK(loader->load(at("https://site.test/"), "", false, "").response.has_value());
    *opened = true;
    CHECK(loader->load(mine, "", false, "").response.has_value());
}

// One thread hears all that a page is told. The pictures it is brought are
// looked at side by side meanwhile, and a request is over once its own has been.
void pictures_are_looked_at_side_by_side()
{
    std::mutex mutex;
    std::vector<std::uint64_t> asked;
    auto const page = std::make_shared<loading::AskingLoader>(
        [&](std::vector<std::uint8_t> const& bytes) {
            std::optional<loading::Ask> const ask = loading::decode_ask(bytes.data(), bytes.size());
            std::lock_guard<std::mutex> const lock(mutex);
            if (auto const* const begin = ask ? std::get_if<loading::Begin>(&*ask) : nullptr)
                asked.push_back(begin->number);
        },
        nullptr, nullptr, nullptr);
    std::atomic<int> looking { 0 };
    std::atomic<bool> may_finish { false };
    std::atomic<int> looked { 0 };
    std::vector<std::shared_ptr<net::FetchTicket>> tickets;
    for (char const* const name : { "https://site.test/1.png", "https://site.test/2.png" })
        tickets.push_back(page->prefetch(at(name), at("https://site.test/"), "", net::ResourceKind::Image, {}, [&](net::FetchResult const& result) {
            ++looking;
            soon([&] { return may_finish.load(); });
            looked += text_of(result) == "a picture";
        }));
    CHECK_EQ(asked.size(), std::size_t { 2 });
    for (std::uint64_t const number : asked) {
        page->hear(loading::encode(loading::Tell { loading::Arrived { number, loading::Result { answer("a picture") } } }));
        page->hear(loading::encode(loading::Tell { loading::Ended { number, {} } }));
    }
    CHECK(soon([&] { return looking == 2; })); // neither waits for the other, and nor did this thread
    CHECK(!tickets[0]->done() && !tickets[1]->done());
    CHECK(page->ahead_pending(at("https://site.test/1.png"), net::ResourceKind::Image, {}));
    may_finish = true;
    CHECK(soon([&] { return tickets[0]->done() && tickets[1]->done(); }));
    CHECK_EQ(looked.load(), 2);
}

int main()
{
    each_way_brings_what_it_brought();
    a_prefetch_is_on_its_way_until_it_has_come();
    the_page_has_its_say();
    a_request_ends_with_what_it_is_for();
    a_file_is_saved_on_the_other_side();
    a_wait_for_the_reader_gives_up_the_turn();
    many_at_once();
    what_makes_no_sense_is_refused();
    the_window_knows_what_failed();
    a_file_is_the_readers_to_open();
    pictures_are_looked_at_side_by_side();
    return sashfold::test::report("test_loader_door");
}
