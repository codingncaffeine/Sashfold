// What a page's engine is made from (ui/PageBeginning.h): the page gets what
// the window gave, a reopened tab's pages with it, and bytes that are not
// right give nothing. And which questions are only the browser's own pages'.

#include "Test.h"
#include "ui/PageAsks.h"
#include "ui/PageBeginning.h"
#include "ui/PdfViewer.h"

#include <chrono>
#include <iostream>
#include <limits>

using namespace sashfold;
using namespace sashfold::ui;

namespace {

HistoryEntry entry(std::string const& address, std::string title)
{
    HistoryEntry made;
    made.url = net::parse_url(address).value_or(net::Url {});
    made.final_url = made.url;
    made.title = std::move(title);
    made.content_type = "text/html";
    made.status = 200;
    return made;
}

begin::Page everything()
{
    begin::Page is;
    is.theme.name = "A theme";
    is.rect = { 1, 2, 300, 400 };
    is.scale = 1.5f;
    is.container = "Work";
    is.history = { entry("https://example.test/a?b=c#d", "One"), entry("about:settings", "Settings") };
    HistoryEntry& page = is.history[0];
    page.bytes = { '<', 'p', '>', 0, 0xff };
    page.csp_headers = { "default-src 'self'" };
    page.csp_report_only_headers = { "img-src 'none'" };
    page.cross_origin_headers = { { "Cross-Origin-Opener-Policy", "same-origin" } };
    page.refresh_header = "5; url=/b";
    page.sent_by = "https://from.test/";
    page.sent_by_opaque = true;
    page.scroll_y = 77;
    page.certificate_token = "a";
    page.certificate_host = "b";
    page.certificate_sha256 = "c";
    page.plain_http_token = "d";
    page.plain_http_url = "http://example.test/";
    is.history[1].internal = true;
    is.history[1].unloaded = true;
    is.index = 1;
    is.scroll_y = 12;
    is.icon = { 1, 2, 3 };
    is.favicon_key = "key";
    is.id = 9;
    is.side = is.panel = is.offscreen = true;
    is.flow = 4;
    is.panel_room = { 0, 0, 25, 26 };
    is.shown = true;
    is.window_active = false;
    is.window_visible = false;
    is.video_layers = false;
    is.in_layers = true;
    is.script_heap_limit = 1u << 30;
    is.downloads_directory = "/downloads";
    is.notifications_available = true;
    is.containers = { { { "Work", 1, 2, 3, 4, 77, "At work", "briefcase" } } };
    is.caret = { false, news::CaretBlinks::Fixed { 500, 10000 } };
    is.spelling = { true, true, false, 7 };
    is.settings = { false, false, true };
    is.devtools_open = true;
    is.devtools_height = 222;
    is.find_open = true;
    is.find_query = "words";
    is.zoom_levels = { { "example.test", 150 } };
    is.default_zoom = 110;
    return is;
}

std::optional<begin::Page> crossed(begin::Page const& is)
{
    std::vector<std::uint8_t> const bytes = begin::encode(is);
    return begin::decode_page(bytes.data(), bytes.size());
}

void a_page_gets_what_it_was_given()
{
    begin::Page const is = everything();
    std::optional<begin::Page> const came = crossed(is);
    CHECK(came.has_value());
    if (!came)
        return;
    CHECK(came->theme == is.theme && came->rect == is.rect && came->scale == is.scale);
    CHECK(came->history.size() == 2 && came->index == 1 && came->scroll_y == 12);
    HistoryEntry const& a = came->history[0];
    HistoryEntry const& b = is.history[0];
    CHECK_EQ(a.url.serialize(), b.url.serialize());
    CHECK_EQ(a.title, b.title);
    CHECK(a.bytes == b.bytes && a.csp_headers == b.csp_headers && a.csp_report_only_headers == b.csp_report_only_headers);
    CHECK(a.cross_origin_headers.size() == 1 && a.cross_origin_headers[0].name == b.cross_origin_headers[0].name
        && a.cross_origin_headers[0].value == b.cross_origin_headers[0].value);
    CHECK(a.refresh_header == b.refresh_header && a.sent_by == b.sent_by && a.sent_by_opaque && a.scroll_y == 77 && a.status == 200);
    CHECK(a.certificate_token == "a" && a.certificate_host == "b" && a.certificate_sha256 == "c" && a.plain_http_token == "d");
    CHECK_EQ(a.plain_http_url, b.plain_http_url);
    CHECK(came->history[1].internal && came->history[1].unloaded && !a.internal && !a.pdf);
    CHECK(came->container == "Work" && came->icon == is.icon && came->favicon_key == "key" && came->id == 9 && came->flow == 4);
    CHECK(came->side && came->panel && came->offscreen && came->shown && !came->blank && came->panel_room == is.panel_room);
    CHECK(!came->window_active && !came->window_visible && !came->video_layers && came->in_layers);
    CHECK(came->script_heap_limit == is.script_heap_limit && came->downloads_directory == is.downloads_directory && came->notifications_available);
    CHECK(came->containers == is.containers && came->caret == is.caret && came->spelling == is.spelling && came->settings == is.settings);
    CHECK(came->devtools_open && came->devtools_height == 222 && came->find_open && came->find_query == "words");
    CHECK(came->zoom_levels == is.zoom_levels && came->default_zoom == 110);
    // Writing it changed nothing of it.
    CHECK(is.history[0].bytes.size() == 5 && is.history[0].title == "One");
}

void the_browsers_own_pages_get_theirs()
{
    begin::OwnPages is;
    is.profile_folder = "/profile";
    is.user_themes_directory = "/themes";
    is.wallpapers_directory = "/wallpapers";
    is.weather_directory = "/weather";
    is.theme_gallery = "https://themes.test/";
    is.bookmark_backups_directory = "/backups";
    is.bookmark_sources_home = "/home";
    is.shipped_theme_file = "/default.json";
    is.theme_file_now = "/nord.json";
    is.theme_presets = { { { "Nord", "/nord.json" } } };
    is.update = { "9.9", true, false, true };
    is.updates_available = false;
    is.notification_sites = { { "https://example.test", true } };
    is.filters = { { { "ads", 12 } }, "/filters" };
    is.languages = { { "en-US" } };
    is.proxies = { true, "proxy.test:80 for http" };
    std::vector<std::uint8_t> const bytes = begin::encode(is);
    std::optional<begin::OwnPages> const came = begin::decode_own_pages(bytes.data(), bytes.size());
    CHECK(came && *came == is);
    for (std::size_t size = 0; size < bytes.size(); ++size)
        CHECK(!begin::decode_own_pages(bytes.data(), size));
}

// What a page that was left gave the window to keep is put back where its
// entry is, and nowhere else.
void a_kept_page_is_put_back()
{
    HistoryEntry left = entry("https://example.test/left", "As it was");
    left.bytes = { 'h', 'i' };
    left.csp_headers = { "default-src 'none'" };
    left.page = 5;
    std::vector<std::uint8_t> const kept = begin::encode_entry(left);
    auto const again = [&](std::uint64_t page, char const* address, std::vector<asks::GoElsewhere::Kept> pages) {
        begin::Page is;
        is.history = { entry(address, "As it is") };
        is.history[0].scroll_y = 31;
        is.history[0].page = page;
        is.pages = std::move(pages);
        std::optional<begin::Page> came = crossed(is);
        CHECK(came && came->history.size() == 1 && came->pages.empty());
        return came ? std::move(came->history.front()) : HistoryEntry {};
    };
    HistoryEntry const back = again(5, "https://example.test/left", { { 4, {} }, { 5, kept } });
    CHECK(back.bytes == left.bytes && back.csp_headers == left.csp_headers && !back.unloaded && back.page == 5);
    CHECK(back.title == "As it is" && back.scroll_y == 31);
    // Fetched again: one nobody kept, one that is another address's, and one
    // whose bytes are no entry's, or more than one's.
    CHECK(again(5, "https://example.test/left", {}).unloaded);
    CHECK(again(5, "https://example.test/left", { { 6, kept } }).unloaded);
    CHECK(again(5, "https://other.test/left", { { 5, kept } }).unloaded && again(5, "https://other.test/left", { { 5, kept } }).bytes.empty());
    std::vector<std::uint8_t> more = kept;
    more.push_back(0);
    CHECK(again(5, "https://example.test/left", { { 5, more } }).unloaded);
    for (std::size_t size = 0; size < kept.size(); ++size)
        CHECK(again(5, "https://example.test/left", { { 5, { kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(size) } } }).bytes.empty());
    // One that never had a number is as it was.
    CHECK(!again(0, "https://example.test/left", { { 0, kept } }).unloaded);
}

void a_pdf_is_opened_again()
{
    std::string const file = "%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj\n"
                             "3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 100 100]>>endobj\ntrailer<</Root 1 0 R>>\n";
    begin::Page is;
    is.history = { entry("https://example.test/a.pdf", "A paper") };
    is.history[0].pdf = open_pdf({ file.begin(), file.end() }, is.history[0].final_url, "a.pdf");
    is.history[0].bytes = { 'o', 'l', 'd' };
    std::optional<begin::Page> const came = crossed(is);
    CHECK(came && came->history.size() == 1 && came->history[0].pdf);
    if (!came || !came->history[0].pdf)
        return;
    PdfHandle const& again = *came->history[0].pdf;
    CHECK(again.bytes == is.history[0].pdf->bytes && again.file_name == "a.pdf" && again.id != is.history[0].pdf->id);
    // The viewer's page is the new document's, under the title it had.
    std::string const page(came->history[0].bytes.begin(), came->history[0].bytes.end());
    CHECK(page.find(again.id) != std::string::npos);
    CHECK_EQ(came->history[0].title, std::string("A paper"));
}

void what_makes_no_sense_is_refused()
{
    auto const refused = [](auto const& change) {
        begin::Page is = everything();
        change(is);
        return !crossed(is).has_value();
    };
    CHECK(!refused([](begin::Page&) { }));
    CHECK(refused([](begin::Page& is) { is.index = 2; }));
    CHECK(refused([](begin::Page& is) { is.scale = 0; }));
    CHECK(refused([](begin::Page& is) { is.scale = std::numeric_limits<float>::quiet_NaN(); }));
    CHECK(refused([](begin::Page& is) { is.history.clear(); is.index = 0; is.blank = true; }));
    std::vector<std::uint8_t> good = begin::encode(everything());
    for (std::size_t size = 0; size < good.size(); ++size)
        CHECK(!begin::decode_page(good.data(), size));
    good.push_back(0);
    CHECK(!begin::decode_page(good.data(), good.size()));
}

void some_questions_are_the_browsers_own_pages()
{
    using What = asks::Plain::What;
    for (What const what : { What::ClearSessionStorage, What::TakeSettings, What::DownloadsSeen, What::SecurityKeySettings, What::OpenPagesAsHomes })
        CHECK(asks::is_for_own_pages(asks::Plain { what }));
    for (What const what : { What::CloseTab, What::SelectTab, What::PasteIntoPage, What::NewPrivateTab, What::CaptureRulesChanged, What::Wake })
        CHECK(!asks::is_for_own_pages(asks::Plain { what }));
    for (asks::PageAsk const& ask : std::initializer_list<asks::PageAsk> { asks::PutOnTheme {}, asks::SetThemePresets {}, asks::SetContainers {},
             asks::SetNotificationSite {}, asks::ForgetZoom {}, asks::MayAskAgain {}, asks::PreviewDownloadBar {}, asks::Search {},
             asks::DockExtension {}, asks::ChooseFiles { .what = asks::ChooseFiles::For::Extension } })
        CHECK(asks::is_for_own_pages(ask));
    for (asks::PageAsk const& ask : std::initializer_list<asks::PageAsk> { asks::ChooseFiles {}, asks::OpenTabBeside {}, asks::MayNotify {},
             asks::AskCapture {}, asks::GoInHistory {}, asks::StepZoom {}, asks::LeaveAnswer {}, asks::ExtensionCall {} })
        CHECK(!asks::is_for_own_pages(ask));
}

void what_it_costs()
{
    begin::Page is = everything();
    auto const began = std::chrono::steady_clock::now();
    int const rounds = 200;
    for (int i = 0; i < rounds; ++i)
        CHECK(crossed(is).has_value());
    std::cout << "begun, written and read: "
              << std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - began).count() / rounds << " us\n";
}

}

int main()
{
    a_page_gets_what_it_was_given();
    the_browsers_own_pages_get_theirs();
    a_kept_page_is_put_back();
    a_pdf_is_opened_again();
    what_makes_no_sense_is_refused();
    some_questions_are_the_browsers_own_pages();
    what_it_costs();
    return sashfold::test::report("test_page_beginning");
}
