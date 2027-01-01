#include "Test.h"

#include "ui/DownloadList.h"
#include "ui/DownloadManager.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// The download manager: a file written as it arrives and named when it is
// whole; a lost connection tried again by itself, from where the file ends
// when the server serves ranges; pause, resume, cancel and remove; what is
// worth another try and what is not; a navigation that turns out to be a
// download; and a download gone on with after the list was written out and
// read back.

using namespace sashfold;
using namespace sashfold::ui;
namespace fs = std::filesystem;

namespace {

using Bytes = std::vector<std::uint8_t>;

Bytes bytes_of(std::size_t size, int seed)
{
    Bytes out(size);
    for (std::size_t i = 0; i < size; ++i)
        out[i] = static_cast<std::uint8_t>((i * 31 + (i >> 7) + static_cast<std::size_t>(seed)) & 0xff);
    return out;
}

Bytes read_all(fs::path const& path)
{
    std::ifstream file(path, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// A server as the manager's fetch sees one: a file with a name for its
// version, ranges of it served or not, and connections lost on demand.
struct FakeServer {
    Bytes content;
    std::string etag = "\"v1\"";
    std::atomic<bool> ranges = true;
    int status = 0; // answers every request with this status and no file, when set
    std::string type = "application/octet-stream";
    std::string disposition;
    std::string coding;
    // For each request in turn, how many bytes arrive before the connection
    // is lost; past the list, all of them.
    std::vector<std::size_t> lost_after;
    std::function<void(std::size_t arrived)> between; // after each piece, on the fetching thread
    std::string refusal; // every request fails with this, when set

    std::mutex mutex;
    std::vector<DownloadManager::Request> seen;

    static std::string const* header_of(DownloadManager::Request const& request, std::string_view name)
    {
        return net::find_header(request.headers, name);
    }

    net::FetchResult operator()(DownloadManager::Request const& request, std::shared_ptr<net::BodySink> const& sink)
    {
        std::size_t index = 0;
        {
            std::lock_guard<std::mutex> const lock(mutex);
            index = seen.size();
            seen.push_back(request);
        }
        if (!refusal.empty())
            return { std::nullopt, refusal };
        sink->request(request.url);
        net::FetchResponse response;
        response.final_url = request.url;
        if (status != 0) {
            response.status = status;
            response.status_text = status == 404 ? "Not Found" : status == 503 ? "Service Unavailable" : "";
            if (!sink->accepts(status, response.headers))
                return { std::move(response), "" };
            sink->end(true);
            response.body_taken = true;
            return { std::move(response), "" };
        }
        std::size_t first = 0;
        std::string const* const range = header_of(request, "range");
        std::string const* const if_range = header_of(request, "if-range");
        if (ranges && range && range->starts_with("bytes=") && (!if_range || *if_range == etag))
            first = static_cast<std::size_t>(std::stoull(range->substr(6)));
        bool const partial = first > 0 && first <= content.size();
        if (!partial)
            first = 0;
        response.status = partial ? 206 : 200;
        response.headers.push_back({ "Content-Type", type });
        response.headers.push_back({ "Content-Length", std::to_string(content.size() - first) });
        response.headers.push_back({ "ETag", etag });
        if (ranges)
            response.headers.push_back({ "Accept-Ranges", "bytes" });
        if (partial)
            response.headers.push_back({ "Content-Range", "bytes " + std::to_string(first) + "-" + std::to_string(content.size() - 1) + "/" + std::to_string(content.size()) });
        if (!disposition.empty())
            response.headers.push_back({ "Content-Disposition", disposition });
        if (!coding.empty())
            response.headers.push_back({ "Content-Encoding", coding });
        if (!sink->accepts(response.status, response.headers)) {
            response.body = content; // whole and decoded, as a fetch hands it over
            return { std::move(response), "" };
        }
        std::size_t const lost = index < lost_after.size() ? lost_after[index] : std::numeric_limits<std::size_t>::max();
        std::size_t arrived = 0;
        for (std::size_t at = first; at < content.size();) {
            if (arrived >= lost) {
                sink->end(false);
                return { std::nullopt, "the connection was lost" };
            }
            std::size_t const piece = std::min<std::size_t>({ 1000, content.size() - at, lost - arrived });
            if (!sink->write(content.data() + at, piece)) {
                sink->end(false);
                return { std::nullopt, "the body was not taken to its end" };
            }
            at += piece;
            arrived += piece;
            if (between)
                between(arrived);
        }
        sink->end(true);
        response.body_taken = true;
        return { std::move(response), "" };
    }
    std::size_t requests()
    {
        std::lock_guard<std::mutex> const lock(mutex);
        return seen.size();
    }
    DownloadManager::Request request(std::size_t index)
    {
        std::lock_guard<std::mutex> const lock(mutex);
        return seen.at(index);
    }
    // A header of one of the requests, as it was sent; nothing when it was not.
    std::optional<std::string> sent(std::size_t index, std::string_view name)
    {
        DownloadManager::Request const asked = request(index);
        std::string const* const value = header_of(asked, name);
        return value ? std::optional<std::string>(*value) : std::nullopt;
    }
};

// A folder of this test's own, a list, a server and a manager between them.
struct Bench {
    fs::path folder;
    std::shared_ptr<DownloadList> list = std::make_shared<DownloadList>();
    FakeServer server;
    std::unique_ptr<DownloadManager> manager;

    explicit Bench(std::string const& name)
    {
        std::error_code error;
        folder = fs::temp_directory_path(error) / ("sashfold-test-download-manager-" + name);
        fs::remove_all(folder, error);
        fs::create_directories(folder, error);
        server.content = bytes_of(10000, 1);
        make_manager();
    }
    ~Bench()
    {
        manager.reset();
        std::error_code error;
        fs::remove_all(folder, error); // only this test's own folder
    }
    void make_manager()
    {
        manager = std::make_unique<DownloadManager>(list);
        manager->set_directory(folder.string());
        manager->set_clock([] { return std::int64_t { 1767606080 }; });
        manager->set_retries(2, 1);
        manager->set_fetch([this](DownloadManager::Request const& request, std::shared_ptr<net::BodySink> const& sink) { return server(request, sink); });
    }
    net::Url url(std::string const& path = "/files/report.bin") const { return *net::parse_url("https://files.example" + path); }
    DownloadEntry entry(std::uint64_t id) const
    {
        std::optional<DownloadEntry> const found = list->find(id);
        CHECK(found.has_value());
        return found ? *found : DownloadEntry {};
    }
    std::size_t files() const
    {
        std::size_t count = 0;
        std::error_code error;
        for (fs::directory_entry const& one : fs::directory_iterator(folder, error)) {
            (void)one;
            ++count;
        }
        return count;
    }
};

}

int main()
{
    // A file arrives whole: written beside its name until then, named when
    // it is, and listed with where it is and how large.
    {
        Bench b("whole");
        std::size_t seen_partway = 0;
        b.server.between = [&](std::size_t arrived) {
            if (arrived == 3000 && b.server.requests() == 1) {
                seen_partway = fs::exists(b.folder / "report.bin.part") && !fs::exists(b.folder / "report.bin") ? 1 : 0;
                std::optional<DownloadEntry> const now = b.list->find(1);
                CHECK(now && now->state == DownloadState::Downloading);
                CHECK(now && now->total == 10000);
            }
        };
        std::uint64_t const id = b.manager->start(b.url(), "https://files.example/", "");
        CHECK_EQ(id, std::uint64_t { 1 });
        b.manager->wait_idle();
        CHECK_EQ(seen_partway, std::size_t { 1 });
        DownloadEntry const done = b.entry(id);
        CHECK(done.state == DownloadState::Done);
        CHECK_EQ(done.file_name, std::string("report.bin"));
        CHECK_EQ(done.path, (b.folder / "report.bin").string());
        CHECK_EQ(done.bytes, std::uint64_t { 10000 });
        CHECK_EQ(done.total, std::uint64_t { 10000 });
        CHECK(done.partial.empty() && done.error.empty());
        CHECK_EQ(done.time, std::int64_t { 1767606080 });
        CHECK(read_all(b.folder / "report.bin") == b.server.content);
        CHECK_EQ(b.files(), std::size_t { 1 });
        CHECK_EQ(b.server.requests(), std::size_t { 1 });
        CHECK(!b.server.sent(0, "range").has_value());
        CHECK_EQ(b.server.request(0).referrer, std::string("https://files.example/"));
        CHECK(!b.manager->busy());

        // A second of the same name stands beside the first, and the name
        // the response gives it comes before the one in its address.
        std::uint64_t const again = b.manager->start(b.url(), "", "");
        b.manager->wait_idle();
        CHECK_EQ(b.entry(again).file_name, std::string("report (1).bin"));
        b.server.disposition = "attachment; filename=\"named by the server.bin\"";
        std::uint64_t const named = b.manager->start(b.url(), "", "", "asked.bin");
        b.manager->wait_idle();
        CHECK_EQ(b.entry(named).file_name, std::string("named by the server.bin"));
        b.server.disposition.clear();
        std::uint64_t const asked = b.manager->start(b.url(), "", "", "asked.bin");
        b.manager->wait_idle();
        CHECK_EQ(b.entry(asked).file_name, std::string("asked.bin"));
    }

    // A connection lost on the way: asked for again by itself, from where
    // the file ends and against the version it began with.
    {
        Bench b("lost");
        b.server.lost_after = { 2500 };
        std::uint64_t const id = b.manager->start(b.url(), "", "work");
        b.manager->wait_idle();
        DownloadEntry const done = b.entry(id);
        CHECK(done.state == DownloadState::Done);
        CHECK(read_all(b.folder / "report.bin") == b.server.content);
        CHECK_EQ(b.server.requests(), std::size_t { 2 });
        std::optional<std::string> const range = b.server.sent(1, "range");
        std::optional<std::string> const if_range = b.server.sent(1, "if-range");
        CHECK(range && *range == "bytes=2500-");
        CHECK(if_range && *if_range == "\"v1\"");
        CHECK_EQ(b.server.request(1).container, std::string("work"));
        CHECK_EQ(b.files(), std::size_t { 1 });
    }

    // Lost too often: listed as failed, with what had arrived kept; the
    // reader's retry goes on from there.
    {
        Bench b("failed");
        b.server.lost_after = { 2000, 1000, 500 };
        std::uint64_t const id = b.manager->start(b.url(), "", "");
        b.manager->wait_idle();
        DownloadEntry const failed = b.entry(id);
        CHECK(failed.state == DownloadState::Failed);
        CHECK_EQ(failed.error, std::string("The connection was lost."));
        CHECK_EQ(failed.bytes, std::uint64_t { 3500 });
        CHECK_EQ(b.server.requests(), std::size_t { 3 }); // the first and two more
        CHECK(fs::exists(b.folder / "report.bin.part"));
        CHECK(!fs::exists(b.folder / "report.bin"));
        CHECK(b.manager->resume(id));
        b.manager->wait_idle();
        CHECK(b.entry(id).state == DownloadState::Done);
        CHECK(read_all(b.folder / "report.bin") == b.server.content);
        std::optional<std::string> const range = b.server.sent(3, "range");
        CHECK(range && *range == "bytes=3500-");
    }

    // Paused by the reader: what has arrived is kept and nothing more is
    // asked for; resumed, it goes on from there.
    {
        Bench b("paused");
        std::uint64_t id = 0;
        b.server.between = [&](std::size_t arrived) {
            if (arrived == 4000 && b.server.requests() == 1)
                CHECK(b.manager->pause(id));
        };
        id = b.manager->start(b.url(), "", "");
        b.manager->wait_idle();
        DownloadEntry const paused = b.entry(id);
        CHECK(paused.state == DownloadState::Paused);
        CHECK_EQ(paused.bytes, std::uint64_t { 4000 });
        CHECK_EQ(fs::file_size(b.folder / "report.bin.part"), std::uintmax_t { 4000 });
        CHECK_EQ(b.server.requests(), std::size_t { 1 });
        CHECK(!b.manager->pause(id)); // it is not on its way
        CHECK(b.manager->resume(id));
        b.manager->wait_idle();
        CHECK(b.entry(id).state == DownloadState::Done);
        CHECK(read_all(b.folder / "report.bin") == b.server.content);
        CHECK_EQ(b.server.requests(), std::size_t { 2 });
        CHECK(!b.manager->resume(id)); // it is whole
    }

    // A server that serves no ranges: resumed, the file comes from its
    // start and is the file, not the file after a part of itself.
    {
        Bench b("no-ranges");
        b.server.ranges = false;
        std::uint64_t id = 0;
        b.server.between = [&](std::size_t arrived) {
            if (arrived == 4000 && b.server.requests() == 1)
                b.manager->pause(id);
        };
        id = b.manager->start(b.url(), "", "");
        b.manager->wait_idle();
        CHECK(b.entry(id).state == DownloadState::Paused);
        CHECK(b.manager->resume(id));
        b.manager->wait_idle();
        CHECK(b.entry(id).state == DownloadState::Done);
        CHECK(!b.server.sent(1, "range").has_value());
        CHECK(read_all(b.folder / "report.bin") == b.server.content);
    }

    // The file changed on the server while ours was held up: it comes
    // whole, as it is now.
    {
        Bench b("changed");
        std::uint64_t id = 0;
        b.server.between = [&](std::size_t arrived) {
            if (arrived == 4000 && b.server.requests() == 1)
                b.manager->pause(id);
        };
        id = b.manager->start(b.url(), "", "");
        b.manager->wait_idle();
        b.server.content = bytes_of(7000, 2);
        b.server.etag = "\"v2\"";
        CHECK(b.manager->resume(id));
        b.manager->wait_idle();
        DownloadEntry const done = b.entry(id);
        CHECK(done.state == DownloadState::Done);
        CHECK_EQ(done.bytes, std::uint64_t { 7000 });
        CHECK(read_all(b.folder / "report.bin") == b.server.content);
        std::optional<std::string> const if_range = b.server.sent(1, "if-range");
        CHECK(if_range && *if_range == "\"v1\"");
    }

    // Canceled: nothing of it is kept, the entry stays, and it can be
    // asked for again from its start. Removed: the entry goes too.
    {
        Bench b("canceled");
        std::uint64_t id = 0;
        bool cancel = true;
        b.server.between = [&](std::size_t arrived) {
            if (arrived == 4000 && cancel)
                CHECK(b.manager->cancel(id));
        };
        id = b.manager->start(b.url(), "", "");
        b.manager->wait_idle();
        DownloadEntry const canceled = b.entry(id);
        CHECK(canceled.state == DownloadState::Canceled);
        CHECK(canceled.partial.empty());
        CHECK_EQ(canceled.bytes, std::uint64_t { 0 });
        CHECK_EQ(b.files(), std::size_t { 0 });
        CHECK(!b.manager->cancel(id));
        cancel = false;
        CHECK(b.manager->resume(id));
        b.manager->wait_idle();
        CHECK(b.entry(id).state == DownloadState::Done);
        CHECK(!b.server.sent(1, "range").has_value());
        CHECK(read_all(b.folder / "report.bin") == b.server.content);

        std::uint64_t gone = 0;
        b.server.between = [&](std::size_t arrived) {
            if (arrived == 4000)
                CHECK(b.manager->remove(gone));
        };
        gone = b.manager->start(b.url("/files/other.bin"), "", "");
        b.manager->wait_idle();
        CHECK(!b.list->find(gone).has_value());
        CHECK(!fs::exists(b.folder / "other.bin") && !fs::exists(b.folder / "other.bin.part"));
        // A file that is whole is left where it is when its entry goes.
        CHECK(b.manager->remove(id));
        CHECK(fs::exists(b.folder / "report.bin"));
        // One held up is taken off with what had arrived of it.
        std::uint64_t held = 0;
        b.server.between = [&](std::size_t arrived) {
            if (arrived == 2000)
                b.manager->pause(held);
        };
        held = b.manager->start(b.url("/files/held.bin"), "", "");
        b.manager->wait_idle();
        CHECK(fs::exists(b.folder / "held.bin.part"));
        CHECK(b.manager->remove(held));
        CHECK(!fs::exists(b.folder / "held.bin.part"));
    }

    // What asking again will not mend is not asked for again; what it may
    // mend is.
    {
        Bench b("answers");
        b.server.status = 404;
        std::uint64_t const missing = b.manager->start(b.url(), "", "");
        b.manager->wait_idle();
        CHECK(b.entry(missing).state == DownloadState::Failed);
        CHECK_EQ(b.entry(missing).error, std::string("The server answered 404 Not Found."));
        CHECK_EQ(b.server.requests(), std::size_t { 1 });
        CHECK_EQ(b.files(), std::size_t { 0 });

        b.server.status = 503;
        std::uint64_t const busy = b.manager->start(b.url(), "", "");
        b.manager->wait_idle();
        CHECK(b.entry(busy).state == DownloadState::Failed);
        CHECK_EQ(b.entry(busy).error, std::string("The server answered 503 Service Unavailable."));
        CHECK_EQ(b.server.requests(), std::size_t { 4 }); // one, and three for this: the first and two more

        b.server.status = 0;
        b.server.refusal = "blocked by filters: ||files.example^";
        std::uint64_t const refused = b.manager->start(b.url(), "", "");
        b.manager->wait_idle();
        CHECK_EQ(b.entry(refused).error, std::string("blocked by filters: ||files.example^"));
        CHECK_EQ(b.server.requests(), std::size_t { 5 });
        b.server.refusal = "cannot connect to files.example";
        std::uint64_t const unreachable = b.manager->start(b.url(), "", "");
        b.manager->wait_idle();
        CHECK_EQ(b.entry(unreachable).error, std::string("cannot connect to files.example"));
        CHECK_EQ(b.server.requests(), std::size_t { 8 });
        // Mended, the retry gets it.
        b.server.refusal.clear();
        CHECK(b.manager->resume(unreachable));
        b.manager->wait_idle();
        CHECK(b.entry(unreachable).state == DownloadState::Done);

        // A file that comes in a coding is written once it is all here.
        b.server.coding = "gzip";
        std::uint64_t const coded = b.manager->start(b.url("/files/coded.bin"), "", "");
        b.manager->wait_idle();
        CHECK(b.entry(coded).state == DownloadState::Done);
        CHECK(read_all(b.folder / "coded.bin") == b.server.content);
    }

    // A navigation: a response that is a page is not taken; one that is a
    // file is, and whoever navigated is told at once, with its bytes still
    // to come.
    {
        Bench b("navigation");
        std::vector<std::uint64_t> taken;
        auto const navigate = [&](std::string const& path) {
            DownloadManager::Request request;
            request.url = b.url(path);
            std::shared_ptr<net::BodySink> const sink
                = b.manager->navigation_sink("https://files.example/list", "", [&](std::uint64_t id) { taken.push_back(id); });
            return b.server(request, sink);
        };
        b.server.type = "text/html; charset=utf-8";
        net::FetchResult const page = navigate("/page.html");
        CHECK(page.response && !page.response->body_taken);
        CHECK(taken.empty());
        CHECK_EQ(b.list->size(), std::size_t { 0 });
        // A page sent as an attachment is a file.
        b.server.disposition = "attachment; filename=saved.html";
        std::size_t told_at = 0;
        b.server.between = [&](std::size_t arrived) {
            if (told_at == 0 && !taken.empty())
                told_at = arrived;
        };
        net::FetchResult const attached = navigate("/page.html");
        CHECK(attached.response && attached.response->body_taken);
        b.manager->wait_idle();
        CHECK_EQ(taken.size(), std::size_t { 1 });
        CHECK_EQ(told_at, std::size_t { 1000 }); // by the first piece
        if (!taken.empty()) {
            DownloadEntry const done = b.entry(taken[0]);
            CHECK(done.state == DownloadState::Done);
            CHECK_EQ(done.file_name, std::string("saved.html"));
            CHECK_EQ(done.url, std::string("https://files.example/page.html"));
            CHECK_EQ(done.referrer, std::string("https://files.example/list"));
        }
        // A PDF opens in the viewer; a small archive may be a theme; an
        // add-on's package is looked at whole. None is taken here.
        b.server.disposition.clear();
        b.server.type = "application/pdf";
        CHECK(!navigate("/paper.pdf").response->body_taken);
        b.server.type = "application/zip";
        CHECK(!navigate("/theme.zip").response->body_taken);
        b.server.type = "application/x-xpinstall";
        CHECK(!navigate("/addon.xpi").response->body_taken);
        CHECK_EQ(taken.size(), std::size_t { 1 });
        // Lost on the way, a navigation's download is the manager's to go
        // on with.
        b.server.type = "application/octet-stream";
        b.server.between = nullptr;
        b.server.lost_after = std::vector<std::size_t>(b.server.requests(), 0);
        b.server.lost_after.push_back(3000);
        net::FetchResult const lost = navigate("/files/big.bin");
        CHECK(!lost.response.has_value());
        b.manager->wait_idle();
        CHECK_EQ(taken.size(), std::size_t { 2 });
        if (taken.size() == 2)
            CHECK(b.entry(taken[1]).state == DownloadState::Done);
        CHECK(read_all(b.folder / "big.bin") == b.server.content);
    }

    // Written out with one held up and read back by the next start: it is
    // there to be gone on with, and goes on from where it stopped. One that
    // was on its way when the file was written is read back as failed.
    {
        Bench b("kept");
        std::uint64_t id = 0;
        std::string on_its_way;
        b.server.between = [&](std::size_t arrived) {
            if (arrived == 3000 && b.server.requests() == 1) {
                on_its_way = b.list->json();
                b.manager->pause(id);
            }
        };
        id = b.manager->start(b.url(), "https://files.example/", "work");
        b.manager->wait_idle();
        std::string const kept = b.list->json();
        CHECK(kept.find("\"state\": \"paused\"") != std::string::npos);
        b.manager.reset();
        b.list = std::make_shared<DownloadList>();
        CHECK(b.list->restore(kept));
        b.make_manager();
        std::vector<DownloadEntry> const read = b.list->entries();
        CHECK_EQ(read.size(), std::size_t { 1 });
        if (read.size() == 1) {
            CHECK(read[0].state == DownloadState::Paused);
            CHECK_EQ(read[0].bytes, std::uint64_t { 3000 });
            CHECK_EQ(read[0].total, std::uint64_t { 10000 });
            CHECK(read[0].ranges);
            CHECK_EQ(read[0].validator, std::string("\"v1\""));
            CHECK_EQ(read[0].container, std::string("work"));
            CHECK(b.manager->resume(read[0].id));
            b.manager->wait_idle();
            CHECK(b.entry(read[0].id).state == DownloadState::Done);
            CHECK(read_all(b.folder / "report.bin") == b.server.content);
            std::optional<std::string> const range = b.server.sent(1, "range");
            CHECK(range && *range == "bytes=3000-");
        }
        DownloadList interrupted;
        CHECK(interrupted.restore(on_its_way));
        std::vector<DownloadEntry> const after = interrupted.entries();
        CHECK_EQ(after.size(), std::size_t { 1 });
        if (after.size() == 1) {
            CHECK(after[0].state == DownloadState::Failed);
            CHECK_EQ(after[0].error, std::string("It was still on its way when the browser was closed."));
            CHECK(after[0].ranges);
        }
    }

    // One at a time: the others wait, and begin in the order they were asked
    // for; never two at once.
    {
        Bench b("turns");
        std::atomic<std::size_t> most { 0 };
        b.server.between = [&](std::size_t) {
            std::size_t const now = b.list->downloading();
            for (std::size_t was = most.load(); was < now && !most.compare_exchange_weak(was, now);) { }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        };
        b.manager->set_at_once(1);
        for (int i = 1; i <= 5; ++i)
            CHECK_EQ(b.manager->start(b.url("/files/" + std::to_string(i) + ".bin"), "", ""), static_cast<std::uint64_t>(i));
        CHECK(b.entry(5).state == DownloadState::Waiting);
        b.manager->wait_idle();
        CHECK_EQ(most.load(), std::size_t { 1 });
        CHECK_EQ(b.server.requests(), std::size_t { 5 });
        for (std::size_t i = 0; i < 5; ++i) {
            CHECK(b.entry(i + 1).state == DownloadState::Done);
            CHECK_EQ(b.server.request(i).url.serialize_path(), "/files/" + std::to_string(i + 1) + ".bin");
        }
    }

    // While one is held on its way: one that waits is begun out of its turn,
    // given up without being asked for, or held up; all are held up and gone
    // on with together; and more room is taken at once.
    {
        Bench b("room");
        std::atomic<bool> hold { true };
        b.server.between = [&](std::size_t) {
            for (int i = 0; i < 5000 && hold.load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        };
        auto const until = [](std::function<bool()> const& met) {
            for (int i = 0; i < 5000 && !met(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return met();
        };
        b.manager->set_at_once(1);
        for (int i = 1; i <= 4; ++i)
            b.manager->start(b.url("/files/" + std::to_string(i) + ".bin"), "", "");
        CHECK(b.manager->resume(3, true));
        CHECK(b.entry(3).state == DownloadState::Downloading);
        CHECK(b.manager->cancel(2));
        CHECK(b.entry(2).state == DownloadState::Canceled);
        CHECK(b.manager->pause(4));
        CHECK(b.entry(4).state == DownloadState::Paused);
        CHECK(b.manager->resume(4));
        CHECK(b.entry(4).state == DownloadState::Waiting);
        CHECK(until([&] { return b.server.requests() == 2; }));
        CHECK_EQ(b.manager->pause_all(), std::size_t { 3 });
        hold = false;
        b.manager->wait_idle();
        for (std::uint64_t const id : { 1, 3, 4 })
            CHECK(b.entry(id).state == DownloadState::Paused);
        CHECK_EQ(b.server.requests(), std::size_t { 2 }); // none was given the turn of one held up
        hold = true;
        CHECK_EQ(b.manager->resume_all(), std::size_t { 3 });
        CHECK_EQ(b.list->downloading(), std::size_t { 1 });
        b.manager->set_at_once(0);
        CHECK_EQ(b.list->downloading(), std::size_t { 3 });
        hold = false;
        b.manager->wait_idle();
        for (std::uint64_t const id : { 1, 3, 4 }) {
            CHECK(b.entry(id).state == DownloadState::Done);
            CHECK(read_all(b.entry(id).path) == b.server.content);
        }
    }

    // A navigation that turned out to be a download is already coming. Over
    // the limit it waits when it can be gone on with from the middle, and
    // comes to its end when it cannot.
    for (bool const ranges : { true, false }) {
        Bench b(ranges ? "navigation-waits" : "navigation-goes-on");
        std::atomic<bool> hold { true };
        b.server.between = [&](std::size_t) {
            for (int i = 0; i < 5000 && hold.load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        };
        b.manager->set_at_once(1);
        b.manager->start(b.url("/files/first.bin"), "", "");
        for (int i = 0; i < 5000 && b.server.requests() == 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        b.server.ranges = ranges;
        std::uint64_t taken = 0;
        DownloadManager::Request request;
        request.url = b.url("/files/second.bin");
        std::shared_ptr<net::BodySink> const sink = b.manager->navigation_sink("", "", [&](std::uint64_t id) { taken = id; });
        if (!ranges)
            hold = false;
        b.server(request, sink);
        CHECK_EQ(taken, std::uint64_t { 2 });
        CHECK(b.entry(2).state == (ranges ? DownloadState::Waiting : DownloadState::Done));
        hold = false;
        b.manager->wait_idle();
        CHECK(b.entry(1).state == DownloadState::Done);
        CHECK(b.entry(2).state == DownloadState::Done);
        CHECK(read_all(b.entry(2).path) == b.server.content);
        CHECK_EQ(b.server.requests(), std::size_t { ranges ? 3u : 2u });
    }

    // Every one that failed is tried again; and a file that is gone from
    // where it was saved is found to be, and found again.
    {
        Bench b("failed-and-gone");
        b.manager->set_retry_count(0);
        b.server.lost_after = { 1000, 2000 };
        b.manager->start(b.url("/files/1.bin"), "", "");
        b.manager->wait_idle();
        b.manager->start(b.url("/files/2.bin"), "", "");
        b.manager->wait_idle();
        CHECK(b.entry(1).state == DownloadState::Failed && b.entry(2).state == DownloadState::Failed);
        CHECK_EQ(b.server.requests(), std::size_t { 2 }); // tried once each
        CHECK_EQ(b.manager->retry_failed(), std::size_t { 2 });
        b.manager->wait_idle();
        CHECK(b.entry(1).state == DownloadState::Done && b.entry(2).state == DownloadState::Done);

        fs::path const saved = b.entry(1).path;
        fs::rename(saved, b.folder / "elsewhere");
        b.manager->look_for_files(6);
        b.manager->wait_idle();
        CHECK(b.entry(1).missing);
        CHECK(!b.entry(2).missing);
        fs::rename(b.folder / "elsewhere", saved);
        b.manager->look_for_files(6);
        b.manager->wait_idle();
        CHECK(!b.entry(1).missing);
    }

    // With nowhere to download to, nothing is begun.
    {
        Bench b("nowhere");
        b.manager->set_directory("");
        CHECK_EQ(b.manager->start(b.url(), "", ""), std::uint64_t { 0 });
        CHECK_EQ(b.list->size(), std::size_t { 0 });
        CHECK_EQ(b.server.requests(), std::size_t { 0 });
    }

    return sashfold::test::report("download manager");
}
