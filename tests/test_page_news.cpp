#include "Test.h"

#include "ui/PageAsks.h"
#include "ui/PageNews.h"

// Every message between the window and its pages comes back from its bytes as it
// was, and bytes that are no message are refused.

using namespace sashfold;
using namespace sashfold::ui;

namespace {

template<typename OneOf> void there_and_back(std::vector<OneOf> const& all)
{
    CHECK_EQ(all.size(), std::variant_size_v<OneOf>); // a new one is to be here too
    for (std::size_t i = 0; i < all.size(); ++i) {
        CHECK_EQ(all[i].index(), i);
        std::vector<std::uint8_t> const bytes = encode(all[i]);
        std::optional<OneOf> const back = decode_one_of<OneOf>(bytes.data(), bytes.size());
        CHECK(back && *back == all[i]);
        // Cut short anywhere, or run on, it is none.
        for (std::size_t size = 0; size < bytes.size(); ++size)
            CHECK(!decode_one_of<OneOf>(bytes.data(), size));
        std::vector<std::uint8_t> longer = bytes;
        longer.push_back(0);
        CHECK(!decode_one_of<OneOf>(longer.data(), longer.size()));
        // With any one byte changed it is another message or none; reading
        // it does no harm (the sanitizers watch).
        for (std::size_t at = 0; at < bytes.size(); ++at) {
            for (std::uint8_t const value : { std::uint8_t { 0 }, std::uint8_t { 0x7f }, std::uint8_t { 0xff } }) {
                std::vector<std::uint8_t> changed = bytes;
                changed[at] = value;
                std::optional<OneOf> const read = decode_one_of<OneOf>(changed.data(), changed.size());
                if (read && encode(*read).size() != changed.size())
                    CHECK(false);
            }
        }
    }
    std::uint8_t const unknown = static_cast<std::uint8_t>(all.size());
    CHECK(!decode_one_of<OneOf>(&unknown, 1));
}

}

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
        news::FilesChosen { 3, { { "/home/reader/a.txt", "/home/reader/b.txt" } } },
        news::CaptureAnswer { 4, false },
    };
    there_and_back(all);
    there_and_back<asks::PageAsk>({
        asks::Plain { asks::Plain::What::SelectTab },
        asks::AskWhereToSave { 1234567890123 },
        asks::FocusToolbar { true },
        asks::OpenDevtools { true },
        asks::DevtoolsView { 1, 2, 300 },
        asks::DragAnswer { "copy" },
        asks::DragData { { { "text/plain", "words" }, { "text/uri-list", "https://example.org/" } } },
        asks::PasteKey { U'V', U'v', true, false, false },
        asks::OpenTab { "https://example.org/", "Work", false },
        asks::PutOnTheme { "/themes/nord.json" },
        asks::AddThemePreset { { "Nord", "/themes/nord.json" } },
        asks::SetThemePresets { { { { "Nord", "/themes/nord.json" } } } },
        asks::SetContainers { { { { "Work", 1, 2, 3, 4, 77, "At work", "briefcase" } } }, "Play" },
        asks::MayNotify { "https://example.org" },
        asks::SetNotificationSite { "https://example.org", false },
        asks::ShowNotice { 7, "https://example.org", "title", "body", "tag", "icon", true, false },
        asks::CloseNotice { 7 },
        asks::BringForward { "token" },
        asks::ForgetZoom { "example.org" },
        asks::MayAskAgain { "https://example.org", "camera" },
        asks::StepZoom { -1 },
        asks::LeaveAnswer { true, false },
        asks::PreviewDownloadBar { asks::PreviewDownloadBar::Held { 0.5f, 2, 0.25f }, true },
        asks::WriteClipboard { "text", "<b>text</b>", { 0x89, 'P', 'N', 'G' } },
        asks::Search { "a word" },
        asks::GoInHistory { -2 },
        asks::DockExtension { "abcdef" },
        asks::ChooseFiles { asks::ChooseFiles::For::Input, 3, true, false, { { "Images", { "*.png" }, { "image/png" } } } },
        asks::OpenTabBeside { "Work", "https://example.org/", true, 5, asks::OpenTabBeside::Form { "text/plain", { 'a', '=', 'b' }, "https://example.org" },
            "https://example.org/from", false },
        asks::AskCapture { 4, "https://example.org", true, true, false },
        asks::CaptureGone { 4 },
        asks::StartDragOut { { { { "text/plain", "words" } } }, true, false },
        asks::ExtensionCall { 11, 12, "tabs.query", "[{}]" },
        asks::ExtensionRowChosen { "abcdef", "https://example.org" },
    });
    std::uint8_t const nowhere[] { 0, 200, 0, 0, 0, 0 }; // a Place of no kind there is
    CHECK(!news::decode(nowhere, sizeof nowhere));
    return sashfold::test::report("test_page_news");
}
