#include "Test.h"

#include "ui/PageNews.h"

// Every message the window has for its pages comes back from its bytes as it
// was, and bytes that are no message are refused.

using namespace sashfold;
using namespace sashfold::ui;

int main()
{
    std::vector<news::PageNews> const all {
        news::Place { news::Place::What::BookmarkSources, "/home/reader" },
        news::ThemePresets { { { "Nord", "/themes/nord.json" }, { "", "" } } },
        news::Containers { { { "Work", 1, 2, 3, 4, 77, "At work", "briefcase" } } },
        news::FilterLists { { { "list", 123456789012 } }, "/lists" },
        news::UpdatesAvailable { true },
        news::UpdateNotice { "9.9.9", true, false, true },
        news::SystemLanguages { { "en-US", "nl" } },
        news::ProxyWords { true, "proxy.example:80 for http" },
        news::ScriptHeapLimit { std::uint64_t { 1 } << 40 },
        news::CaretBlinks { true, news::CaretBlinks::Fixed { 500, 0 } },
        news::WindowActive { true },
        news::WindowVisible { true },
        news::Notifications { { { "https://example.org", false } }, true },
        news::Devtools { true },
        news::DevtoolsHeight { -1 },
        news::CloseMenus {},
        news::ClockMoved {},
        news::PermissionsChanged {},
        news::CaptureDevicesChanged {},
        news::ClearSessionStorage {},
    };
    CHECK_EQ(all.size(), std::variant_size_v<news::PageNews>); // a new one is to be here too
    for (std::size_t i = 0; i < all.size(); ++i) {
        CHECK_EQ(all[i].index(), i);
        std::vector<std::uint8_t> bytes = news::encode(all[i]);
        std::optional<news::PageNews> const back = news::decode(bytes.data(), bytes.size());
        CHECK(back && *back == all[i]);
        CHECK(!news::decode(bytes.data(), bytes.size() - 1));
        bytes.push_back(0);
        CHECK(!news::decode(bytes.data(), bytes.size()));
    }
    std::uint8_t const unknown = static_cast<std::uint8_t>(all.size());
    CHECK(!news::decode(&unknown, 1));
    std::uint8_t const nowhere[] { 0, 200, 0, 0, 0, 0 }; // a Place of no kind there is
    CHECK(!news::decode(nowhere, sizeof nowhere));
    return sashfold::test::report("test_page_news");
}
