#include "Test.h"

#include "ui/DownloadList.h"
#include "ui/DownloadsPage.h"

#include <limits>
#include <string>
#include <vector>

// The list of what the reader has downloaded: the latest first, searched by
// name and address, taken off one at a time or by time, the file it is kept
// in, sizes in words, and the page that manages it.

using namespace sashfold;
using namespace sashfold::ui;

namespace {

DownloadEntry entry_of(std::string name, std::string url, std::uint64_t bytes, std::int64_t time, std::string error = {})
{
    DownloadEntry entry;
    entry.file_name = name;
    entry.path = error.empty() ? "/home/reader/Downloads/" + name : std::string();
    entry.url = std::move(url);
    entry.content_type = "application/octet-stream";
    entry.bytes = bytes;
    entry.time = time;
    entry.error = std::move(error);
    return entry;
}

std::string names_of(std::vector<DownloadEntry> const& entries)
{
    std::string out;
    for (DownloadEntry const& entry : entries)
        out += (out.empty() ? "" : " ") + entry.file_name;
    return out;
}

}

int main()
{
    // Sizes as a list of files says them, in units of a thousand.
    CHECK_EQ(download_size_words(0), "0 bytes");
    CHECK_EQ(download_size_words(1), "1 byte");
    CHECK_EQ(download_size_words(999), "999 bytes");
    CHECK_EQ(download_size_words(1000), "1.0 KB");
    CHECK_EQ(download_size_words(1500), "1.5 KB");
    CHECK_EQ(download_size_words(9949), "9.9 KB");
    CHECK_EQ(download_size_words(12345), "12 KB");
    CHECK_EQ(download_size_words(999949), "1000 KB");
    CHECK_EQ(download_size_words(1000000), "1.0 MB");
    CHECK_EQ(download_size_words(12000000), "12 MB");
    CHECK_EQ(download_size_words(1234000000), "1.2 GB");
    CHECK_EQ(download_size_words(5000000000000), "5.0 TB");

    // The latest first; each with an id of its own; searched by every word,
    // in the name or the address, whatever its case.
    {
        DownloadList list;
        CHECK_EQ(list.size(), std::size_t { 0 });
        CHECK_EQ(list.changes(), std::uint64_t { 0 });
        std::uint64_t const first = list.add(entry_of("report.pdf", "https://files.example/2026/report.pdf", 120000, 1000));
        std::uint64_t const second = list.add(entry_of("Photo.JPG", "https://pictures.example/a/photo", 3400000, 2000));
        std::uint64_t const third = list.add(entry_of("broken.zip", "https://files.example/broken.zip", 0, 3000, "the disk is full"));
        CHECK(first != second && second != third && first != 0);
        CHECK(list.changes() > 0);
        CHECK_EQ(names_of(list.entries()), "broken.zip Photo.JPG report.pdf");
        CHECK_EQ(names_of(list.entries("photo")), "Photo.JPG");
        CHECK_EQ(names_of(list.entries("FILES.example")), "broken.zip report.pdf");
        CHECK_EQ(names_of(list.entries("files report")), "report.pdf");
        CHECK_EQ(names_of(list.entries("nothing")), "");
        CHECK_EQ(names_of(list.entries("   ")), "broken.zip Photo.JPG report.pdf");
        CHECK(list.find(second).has_value() && list.find(second)->file_name == "Photo.JPG");
        CHECK(!list.find(999).has_value());

        // Off the list one at a time.
        CHECK(list.remove(second));
        CHECK(!list.remove(second));
        CHECK_EQ(names_of(list.entries()), "broken.zip report.pdf");

        // The file: read back, it is the same list, a failure and all.
        std::string const text = list.json();
        CHECK(text.find("\"version\": 1") != std::string::npos);
        CHECK(text.find("\"error\": \"the disk is full\"") != std::string::npos);
        DownloadList back;
        CHECK(back.restore(text));
        CHECK_EQ(back.json(), text);
        CHECK_EQ(names_of(back.entries()), "broken.zip report.pdf");
        CHECK(back.entries()[0].error == "the disk is full" && back.entries()[0].path.empty());
        CHECK_EQ(back.entries()[1].bytes, std::uint64_t { 120000 });
        CHECK(!back.restore("not json"));
        CHECK(!back.restore("{ \"pages\": [] }"));
        CHECK_EQ(back.size(), std::size_t { 2 });
        // An empty list is a file too; an entry without a name is left out.
        CHECK(back.restore(DownloadList().json()));
        CHECK_EQ(back.size(), std::size_t { 0 });
        CHECK(back.restore("{ \"downloads\": [ { \"path\": \"/x\" }, { \"name\": \"kept.txt\", \"bytes\": 5 }, 7 ] }"));
        CHECK_EQ(names_of(back.entries()), "kept.txt");

        // By time: from a moment up to, not including, another.
        CHECK_EQ(list.clear(1000, 3000), std::size_t { 1 }); // the report; the end is not included
        CHECK_EQ(names_of(list.entries()), "broken.zip");
        std::uint64_t const before = list.changes();
        CHECK_EQ(list.clear(0, 3000), std::size_t { 0 });
        CHECK_EQ(list.changes(), before);
        CHECK_EQ(list.clear(0, std::numeric_limits<std::int64_t>::max()), std::size_t { 1 });
        CHECK_EQ(list.size(), std::size_t { 0 });
    }

    // Past what is kept, the oldest go.
    {
        DownloadList list;
        for (std::size_t i = 0; i < DownloadList::kept + 5; ++i)
            list.add(entry_of("file" + std::to_string(i), "https://files.example/" + std::to_string(i), 1, static_cast<std::int64_t>(i)));
        CHECK_EQ(list.size(), DownloadList::kept);
        CHECK_EQ(list.entries().back().file_name, "file5");
        CHECK_EQ(list.entries().front().file_name, "file" + std::to_string(DownloadList::kept + 4));
    }

    // The page's own address.
    {
        DownloadsRequest const none = downloads_request_of(std::nullopt);
        CHECK(!none.acts() && none.search.empty());
        DownloadsRequest const search = downloads_request_of(std::string("q=+two+words+"));
        CHECK_EQ(search.search, "two words");
        CHECK(!search.acts());
        CHECK_EQ(downloads_view_address(search), "about:downloads?q=two%20words");
        DownloadsRequest const open = downloads_request_of(std::string("open=3&q=x"));
        CHECK(open.acts() && open.open && *open.open == 3);
        CHECK_EQ(downloads_view_address(open), "about:downloads?q=x");
        CHECK(downloads_request_of(std::string("show=4")).show.has_value());
        CHECK(downloads_request_of(std::string("again=5")).again.has_value());
        CHECK(downloads_request_of(std::string("remove=6")).remove.has_value());
        CHECK(downloads_request_of(std::string("clear=1")).clear);
        CHECK(!downloads_request_of(std::string("open=abc")).acts());
        CHECK_EQ(downloads_view_address(none), "about:downloads");
    }

    // The page: a row a download, with what can be done with it; what a
    // name or an address holds never becomes markup.
    {
        DownloadsPageContent content;
        content.kept = 3;
        content.folder = "/home/reader/Downloads";
        DownloadEntry saved = entry_of("a <b>.pdf", "https://files.example/a?x=1&y=2", 1500, 1000);
        saved.id = 7;
        DownloadEntry gone = entry_of("gone.zip", "https://files.example/gone.zip", 2000000, 900);
        gone.id = 6;
        DownloadEntry failed = entry_of("failed.bin", "https://files.example/failed.bin", 0, 800, "the disk is full");
        failed.id = 5;
        content.rows.push_back({ saved, "Today, 9:42 AM", true });
        content.rows.push_back({ gone, "Yesterday, 4:05 PM", false });
        content.rows.push_back({ failed, "Monday, January 5, 2026, 9:41 AM", true });
        std::string const page = downloads_page(content);
        CHECK(page.find("<title>Downloads</title>") != std::string::npos);
        CHECK(page.find("a &lt;b&gt;.pdf") != std::string::npos);
        CHECK(page.find("<b>.pdf") == std::string::npos);
        CHECK(page.find("https://files.example/a?x=1&amp;y=2") != std::string::npos);
        CHECK(page.find("1.5 KB \xC2\xB7 Today, 9:42 AM") != std::string::npos);
        CHECK(page.find("/home/reader/Downloads") != std::string::npos);
        // A file that is there can be opened and shown; every one with an
        // address can be downloaded again and taken off the list.
        CHECK(page.find("href=\"about:downloads?open=7\">Open</a>") != std::string::npos);
        CHECK(page.find("href=\"about:downloads?show=7\">Show in folder</a>") != std::string::npos);
        CHECK(page.find("href=\"about:downloads?again=7\">Download again</a>") != std::string::npos);
        CHECK(page.find("href=\"about:downloads?remove=7\">Remove from list</a>") != std::string::npos);
        // One whose file is gone, and one that failed, cannot be opened.
        CHECK(page.find("about:downloads?open=6") == std::string::npos);
        CHECK(page.find("about:downloads?show=6") == std::string::npos);
        CHECK(page.find("about:downloads?again=6") != std::string::npos);
        CHECK(page.find("the file is no longer there") != std::string::npos);
        CHECK(page.find("about:downloads?open=5") == std::string::npos);
        CHECK(page.find("Failed: the disk is full") != std::string::npos);
        CHECK(page.find("about:downloads?clear=1") != std::string::npos);

        // Searching keeps the search in what a row asks.
        content.view.search = "files";
        std::string const found = downloads_page(content);
        CHECK(found.find("3 downloads found") != std::string::npos);
        CHECK(found.find("about:downloads?remove=7&amp;q=files") != std::string::npos);
        CHECK(found.find("about:downloads?clear=1") == std::string::npos);

        // Nothing yet, nothing found, nowhere to save.
        DownloadsPageContent empty;
        CHECK(downloads_page(empty).find("Nothing has been downloaded yet.") != std::string::npos);
        CHECK(downloads_page(empty).find("No downloads folder is set") != std::string::npos);
        empty.view.search = "zebra";
        CHECK(downloads_page(empty).find("No download's name or address holds those words.") != std::string::npos);
        empty.notice = "Removed report.pdf from the list.";
        CHECK(downloads_page(empty).find("<p class=\"notice\">Removed report.pdf from the list.</p>") != std::string::npos);
    }

    // Downloads that are not whole: where each stands is kept in the file,
    // one that was on its way when the file was written is read back as
    // failed and to be gone on with, and clearing leaves what is on its way
    // or held up.
    {
        DownloadList list;
        DownloadEntry coming = entry_of("big.iso", "https://files.example/big.iso", 3000000, 100);
        coming.path.clear();
        coming.state = DownloadState::Downloading;
        coming.total = 12000000;
        coming.partial = "/home/reader/Downloads/big.iso.part";
        coming.ranges = true;
        coming.validator = "\"v1\"";
        coming.referrer = "https://files.example/";
        coming.container = "Work";
        std::uint64_t const first = list.add(coming);
        DownloadEntry held = coming;
        held.file_name = "held.zip";
        held.state = DownloadState::Paused;
        std::uint64_t const second = list.add(held);
        list.add(entry_of("done.txt", "https://files.example/done.txt", 5, 200));
        // One handed over with an error has failed, whatever else it says.
        std::uint64_t const broken = list.add(entry_of("broken.bin", "https://files.example/broken.bin", 0, 300, "the disk is full"));
        CHECK(list.find(broken) && list.find(broken)->state == DownloadState::Failed);
        CHECK_EQ(list.downloading(), std::size_t { 1 });
        CHECK(list.find(first)->unfinished() && list.find(second)->unfinished() && !list.find(broken)->unfinished());

        // How much has arrived is told often and is no change to be saved.
        std::uint64_t const changes = list.changes();
        list.note_progress(first, 4000000);
        CHECK_EQ(list.find(first)->bytes, std::uint64_t { 4000000 });
        CHECK_EQ(list.changes(), changes);
        CHECK_EQ(list.progress(), std::uint64_t { 1 });
        CHECK(list.update(second, [](DownloadEntry& entry) { entry.bytes = 77; }));
        CHECK_EQ(list.find(second)->bytes, std::uint64_t { 77 });
        CHECK_EQ(list.changes(), changes + 1);
        CHECK(!list.update(999, [](DownloadEntry&) { }));

        std::string const json = list.json();
        CHECK(json.find("\"state\": \"downloading\"") != std::string::npos);
        CHECK(json.find("\"state\": \"paused\"") != std::string::npos);
        CHECK(json.find("\"partial\": \"/home/reader/Downloads/big.iso.part\"") != std::string::npos);
        DownloadList back;
        CHECK(back.restore(json));
        std::vector<DownloadEntry> const read = back.entries();
        CHECK_EQ(names_of(read), std::string("broken.bin done.txt held.zip big.iso"));
        if (read.size() == 4) {
            CHECK(read[3].state == DownloadState::Failed);
            CHECK_EQ(read[3].error, std::string("It was still on its way when the browser was closed."));
            CHECK_EQ(read[3].total, std::uint64_t { 12000000 });
            CHECK(read[3].ranges);
            CHECK_EQ(read[3].validator, std::string("\"v1\""));
            CHECK_EQ(read[3].container, std::string("Work"));
            CHECK(read[2].state == DownloadState::Paused);
            CHECK(read[1].state == DownloadState::Done);
            CHECK(read[0].state == DownloadState::Failed);
        }
        CHECK_EQ(back.downloading(), std::size_t { 0 });
        // One that was waiting its turn is read back to be tried again too.
        DownloadList queue;
        DownloadEntry next;
        next.file_name = "next.bin";
        next.state = DownloadState::Waiting;
        queue.add(next);
        CHECK(back.restore(queue.json()));
        CHECK(back.size() == 1 && back.entries()[0].state == DownloadState::Failed);
        CHECK(back.size() == 1 && back.entries()[0].error == "It was still waiting its turn when the browser was closed.");
        CHECK(back.restore(json));

        CHECK_EQ(list.clear(0, std::numeric_limits<std::int64_t>::max()), std::size_t { 2 });
        CHECK_EQ(names_of(list.entries()), std::string("held.zip big.iso"));
    }

    // The page's rows for them: how much has arrived and how fast, what is
    // held up, what failed and what of it is kept, and what can be done to
    // each.
    {
        DownloadsPageContent content;
        DownloadEntry coming = entry_of("big.iso", "https://files.example/big.iso", 3000000, 100);
        coming.id = 1;
        coming.path.clear();
        coming.state = DownloadState::Downloading;
        coming.total = 12000000;
        coming.partial = "/home/reader/Downloads/big.iso.part";
        content.rows.push_back({ coming, "Today, 9:41 AM", false, 1500000.0 });
        DownloadEntry held = coming;
        held.id = 2;
        held.file_name = "held.zip";
        held.state = DownloadState::Paused;
        content.rows.push_back({ held, "Today, 9:41 AM", false, 0 });
        DownloadEntry lost = coming;
        lost.id = 3;
        lost.file_name = "lost.bin";
        lost.state = DownloadState::Failed;
        lost.error = "The connection was lost.";
        content.rows.push_back({ lost, "Today, 9:41 AM", false, 0 });
        DownloadEntry given_up = coming;
        given_up.id = 4;
        given_up.file_name = "given-up.bin";
        given_up.state = DownloadState::Canceled;
        given_up.bytes = 0;
        given_up.partial.clear();
        content.rows.push_back({ given_up, "Today, 9:41 AM", false, 0 });
        std::string const page = downloads_page(content);
        CHECK(page.find("3.0 MB of 12 MB \xC2\xB7 25% \xC2\xB7 1.5 MB/s \xC2\xB7 6 s left") != std::string::npos);
        CHECK(page.find("style=\"width: 25%\"") != std::string::npos);
        CHECK(page.find("about:downloads?pause=1") != std::string::npos);
        CHECK(page.find("about:downloads?cancel=1") != std::string::npos);
        CHECK(page.find("about:downloads?open=1") == std::string::npos);
        CHECK(page.find("Paused \xC2\xB7 3.0 MB of 12 MB") != std::string::npos);
        CHECK(page.find("about:downloads?resume=2\">Resume") != std::string::npos);
        CHECK(page.find("about:downloads?cancel=2") != std::string::npos);
        CHECK(page.find("Failed: The connection was lost.") != std::string::npos);
        CHECK(page.find("3.0 MB of 12 MB kept") != std::string::npos);
        CHECK(page.find("about:downloads?resume=3\">Retry") != std::string::npos);
        CHECK(page.find("about:downloads?cancel=3") == std::string::npos);
        CHECK(page.find("about:downloads?resume=4\">Download again") != std::string::npos);
        CHECK(page.find("about:downloads?remove=4") != std::string::npos);
        // A file whose size the server did not say has no percent to show.
        content.rows[0].entry.total = 0;
        std::string const unsized = downloads_page(content);
        CHECK(unsized.find("3.0 MB \xC2\xB7 1.5 MB/s") != std::string::npos);
        CHECK(unsized.find("class=\"done unknown\"") != std::string::npos);

        DownloadsRequest const asked = downloads_request_of(std::string("pause=7&q=iso"));
        CHECK(asked.pause == std::optional<std::uint64_t>(7));
        CHECK(asked.acts());
        CHECK(downloads_request_of(std::string("resume=7")).acts());
        CHECK(downloads_request_of(std::string("cancel=7")).acts());

        CHECK_EQ(download_time_left(9000000, 1500000.0), std::string("6 s left"));
        CHECK_EQ(download_time_left(100, 1500000.0), std::string("1 s left"));
        CHECK_EQ(download_time_left(90000000, 1000000.0), std::string("2 min left"));
        CHECK_EQ(download_time_left(7500000000ull, 1000000.0), std::string("2 h 5 min left"));
        CHECK_EQ(download_time_left(7200000000ull, 1000000.0), std::string("2 h left"));
        CHECK_EQ(download_time_left(1000, 0.0), std::string());
    }

    return sashfold::test::report("downloads list");
}
