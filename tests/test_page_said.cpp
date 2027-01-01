// What a page says of itself (ui/PageSaid.h): it is the same on the other
// side, what the window has no business knowing stays behind, and bytes that
// are not right give nothing.

#include "Test.h"
#include "ui/PageSaid.h"

#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <limits>
#include <numeric>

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

said::Said everything()
{
    said::Said is;
    is.history = { entry("https://example.test/a?b=c#d", "One"), entry("about:blank", ""), entry("data:text/plain,x y", "Three"), HistoryEntry {} };
    is.history[0].bytes = { 1, 2, 3 };
    is.history[1].internal = true;
    is.history[1].error = "no answer";
    is.history[1].certificate_token = "secret";
    is.history[1].plain_http_token = "secret";
    is.history[2].scroll_y = 1234;
    is.history[2].pushed = true;
    is.history[2].unloaded = true;
    is.index = 2;
    is.navigating = true;
    is.load_address = "https://example.test/next";
    is.loads_heard = 7;
    is.loads_begun = 8;
    is.status = "Waiting";
    is.icon = std::vector<std::uint8_t> { 9, 8 };
    is.favicon_key = "key";
    is.fullscreen = true;
    is.recording.microphone = true;
    is.modal = true;
    is.find_status = "3 of 12";
    is.window_request = Browser::WindowRequest::ExitFullscreen;
    is.requests = { { 1, 2 }, {}, { 3 } };
    is.wanted_width = 300;
    is.wanted_height = 200;
    is.cursor = platform::Cursor::ZoomOut;
    is.text_input_area = Rect { -5, 6, 1, 20 };
    is.field_message = FieldMessage { "Please fill this in", { 1, 2, 30, 40 } };
    PickerTold& picker = is.picker.emplace();
    picker.name = "Color";
    picker.box = { 3, 4, 50, 60 };
    PickerPart part;
    part.kind = PickerPart::Kind::Slider;
    part.name = "Hue";
    part.now = 0.5;
    part.most = 1;
    part.focused = true;
    picker.parts = { part, {} };
    is.profile.restyles = 11;
    is.profile.last_paint_ms = 1.5;
    is.account.engine_ms = 2.5;
    is.account.ic_misses = 12;
    is.loading = true;
    is.guards_leaving = true;
    return is;
}

std::optional<said::Said> crossed(said::Said const& is)
{
    std::vector<std::uint8_t> const bytes = said::encode(is);
    return said::decode_said(bytes.data(), bytes.size());
}

void it_is_the_same_on_the_other_side()
{
    said::Said const is = everything();
    std::optional<said::Said> const came = crossed(is);
    CHECK(came.has_value());
    if (!came)
        return;
    CHECK(static_cast<said::Where const&>(*came) == is);
    CHECK_EQ(came->history[0].content_type, std::string("text/html"));
    CHECK_EQ(came->history[0].status, 200);
    CHECK_EQ(came->history[2].scroll_y, 1234);
    CHECK(came->history[2].pushed);
    CHECK_EQ(came->status, is.status);
    CHECK(came->icon == is.icon && came->favicon_key == is.favicon_key);
    CHECK(came->fullscreen && came->recording == is.recording && came->modal && !came->menu_open);
    CHECK_EQ(came->find_status, is.find_status);
    CHECK(came->window_request == is.window_request && came->cursor == is.cursor);
    CHECK(came->requests == is.requests);
    CHECK(came->wanted_width == 300 && came->wanted_height == 200);
    CHECK(came->text_input_area == is.text_input_area && came->field_message == is.field_message && came->picker == is.picker);
    CHECK(came->profile.restyles == 11 && came->profile.last_paint_ms == 1.5);
    CHECK(came->account.engine_ms == 2.5 && came->account.ic_misses == 12);
    CHECK(came->loading && came->guards_leaving);
    // Every number a page counts has a place of its own: none is left out,
    // and none is said twice.
    using InProfile = std::array<std::uint64_t, sizeof(Profile) / 8>;
    using InAccount = std::array<std::uint64_t, sizeof(Browser::EngineAccount) / 8>;
    InProfile in_profile {};
    InAccount in_account {};
    std::iota(in_profile.begin(), in_profile.end(), std::uint64_t { 1 });
    std::iota(in_account.begin(), in_account.end(), std::uint64_t { 1000 });
    said::Said counted;
    counted.profile = std::bit_cast<Profile>(in_profile);
    counted.account = std::bit_cast<Browser::EngineAccount>(in_account);
    std::optional<said::Said> const read = crossed(counted);
    CHECK(read && std::bit_cast<InProfile>(read->profile) == in_profile && std::bit_cast<InAccount>(read->account) == in_account);
    CHECK(crossed(said::Said {}).has_value()); // a tab that has shown nothing
}

void what_is_the_pages_own_stays_there()
{
    said::Said is = everything();
    is.bookmarks = Bookmarks {};
    std::vector<std::uint8_t> const bytes = said::encode(is);
    std::string const text(bytes.begin(), bytes.end());
    CHECK(text.find("secret") == std::string::npos);
    std::optional<said::Said> const came = crossed(is);
    CHECK(came && came->history[0].bytes.empty() && came->history[1].certificate_token.empty() && !came->bookmarks);
}

void what_makes_no_sense_is_refused()
{
    auto const refused = [](auto const& change) {
        said::Said is = everything();
        change(is);
        return !crossed(is).has_value();
    };
    CHECK(!refused([](said::Said&) { }));
    CHECK(refused([](said::Said& is) { is.index = 4; }));
    CHECK(refused([](said::Said& is) { is.index = std::numeric_limits<std::size_t>::max(); }));
    CHECK(refused([](said::Said& is) { is.history.clear(); }));
    CHECK(refused([](said::Said& is) { is.cursor = static_cast<platform::Cursor>(99); }));
    CHECK(refused([](said::Said& is) { is.window_request = static_cast<Browser::WindowRequest>(-1); }));
    CHECK(refused([](said::Said& is) { is.wanted_width = -1; }));
    CHECK(refused([](said::Said& is) { is.wanted_height = std::numeric_limits<int>::max(); }));
    CHECK(refused([](said::Said& is) { is.text_input_area->x = std::numeric_limits<int>::min(); }));
    CHECK(refused([](said::Said& is) { is.field_message->field.width = -3; }));
    CHECK(refused([](said::Said& is) { is.picker->box.height = std::numeric_limits<int>::max(); }));
    CHECK(refused([](said::Said& is) { is.picker->parts[0].now = std::numeric_limits<double>::quiet_NaN(); }));
    CHECK(refused([](said::Said& is) { is.picker->parts[1].box.y = std::numeric_limits<int>::max(); }));
    CHECK(refused([](said::Said& is) { is.picker->parts.resize(5000); }));
    // An address no parser would have given.
    CHECK(refused([](said::Said& is) { is.history[0].url.host = "exa mple"; }));
}

void any_byte_may_be_wrong()
{
    std::vector<std::uint8_t> const good = said::encode(everything());
    for (std::size_t size = 0; size < good.size(); ++size)
        CHECK(!said::decode_said(good.data(), size));
    std::vector<std::uint8_t> longer = good;
    longer.push_back(0);
    CHECK(!said::decode_said(longer.data(), longer.size()));
    for (std::size_t at = 0; at < good.size(); ++at) {
        for (std::uint8_t const value : { std::uint8_t { 0 }, std::uint8_t { 1 }, std::uint8_t { 0x7f }, std::uint8_t { 0xff } }) {
            std::vector<std::uint8_t> changed = good;
            changed[at] = value;
            std::optional<said::Said> const read = said::decode_said(changed.data(), changed.size());
            CHECK(!read || read->index < read->history.size() || read->index == 0);
        }
    }
    std::vector<std::uint8_t> const where = said::encode(static_cast<said::Where const&>(everything()));
    std::optional<said::Where> const came = said::decode_where(where.data(), where.size());
    CHECK(came && *came == everything());
    CHECK(!said::decode_where(where.data(), where.size() - 1));
}

void what_it_costs()
{
    said::Said is = everything();
    for (int i = 0; i < 50; ++i)
        is.history.push_back(entry("https://example.test/some/longer/path/" + std::to_string(i) + "?query=some+words&page=2", "A page of some length"));
    auto const began = std::chrono::steady_clock::now();
    int const rounds = 200;
    for (int i = 0; i < rounds; ++i)
        CHECK(crossed(is).has_value());
    std::cout << "said and read, 54 pages in the history: "
              << std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - began).count() / rounds << " us\n";
}

}

int main()
{
    it_is_the_same_on_the_other_side();
    what_is_the_pages_own_stays_there();
    what_makes_no_sense_is_refused();
    any_byte_may_be_wrong();
    what_it_costs();
    return sashfold::test::report("test_page_said");
}
