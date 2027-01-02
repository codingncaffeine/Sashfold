#include "Test.h"

#include "ui/PageAsks.h"
#include "ui/PageNews.h"
#include "ui/ProfileDoor.h"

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
    // A theme that says something of everything there is a kind of.
    Theme a_theme = Theme::from_json(R"({ "name": "Test", "tab-shape": "floating", "accent": "#123456", "font-size": 15 })");
    a_theme.frame_pictures.push_back({ "/themes/frame.png", ThemePicture::Hold::Center, ThemePicture::Hold::End, true, false });
    a_theme.new_tab_text = Color::rgba(1, 2, 3, 4);
    a_theme.download_bar = builtin_download_bars().front().look;
    a_theme.download_bar->pictures[DownloadBarLook::Moving] = "/themes/bird.png";
    a_theme.scroll_step = 77;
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
        news::FilesChosen { 3, { { { 1, "a.txt", 12, 1.5, "text/plain", "a/a.txt" } } }, { "b.txt" } },
        news::CaptureAnswer { 4, false },
        news::Act { news::Act::What::StartPicking },
        news::PointerMoved { -1, 70000, true },
        news::PointerPressed { 1, 2, 3, { true, false, true }, true },
        news::PointerReleased { 2 },
        news::Wheel { 1, 2, -3, { false, true, false }, 9 },
        news::ScrollPixels { 1, 2, -3, 4, 10 },
        news::ZoomAt { 1, 2, -1, true },
        news::KeyPressed { platform::Key::Letter, U'V', U'v', { true, false, false }, false, true, news::Clipboard { "text", "<b>text</b>", { 1, 2 } } },
        news::Paste { true, std::nullopt },
        news::Typed { 0x1f600 },
        news::Composed { "\xe3\x81\x82", true },
        news::FocusEntered { true },
        news::OpenMenu { 5, 6, true },
        news::Find { true, "word", true },
        news::FindStep { -1 },
        news::DragEntered { 7, 8, { "Files" }, { { 1, "a.txt", 12, 1.5, "text/plain", "a/a.txt" } } },
        news::DragMoved { 7, 8 },
        news::DragDropped { 7, 8, { { "text/plain", "words" } } },
        news::DragOutEnded { "move" },
        news::Load { "https://example.org/", news::Load::How::Reload, true, news::Load::Form { "text/plain", { 'a' }, "https://example.org" }, true,
            { "https://example.org/from", true }, 12 },
        news::Open { "https://example.org/", { "", false } },
        news::GoBy { -2 },
        news::Reload { 13 },
        news::BecomeNewTab { "Work" },
        news::ShowInternal { "<p>words</p>", "about:blank", "Done" },
        news::Shown { true },
        news::Status { "Done" },
        news::MayClose { true },
        news::NotificationAnswered { "https://example.org", "granted" },
        news::NoticeEvent { 7, "click", "token" },
        news::SignInFlow { 3 },
        news::ExtensionOverPage { "abcdef", true },
        news::ThemeIs { a_theme },
        news::FramesAsked { -1, "document", true, true, 1, 2, 3 },
        news::Inject { "abcdef", { { "1 + 1", "a.js" } }, { { "key", "p { color: red }", "", true, false } }, true, false, "world", true, false, true, false,
            { 0, -1 }, { "document" }, 1, "https://example.org", 2, 3 },
        news::AreaChanged { "https://example.org", "key", std::nullopt, "value", "https://example.org/a", 9, true },
        news::PageSettings { false, true, true, true, false },
        news::SpellingIs { true, true, false, 7 },
        news::CameBack { 3, 4, "Downloading notes.zip", "Nord" },
        news::DoneToWindow { 5, 6, { bindings::WindowDeed::What::Message, true, "https://example.org", "https://example.com", "", "", 0, { 1, 2, 3 }, { { { 7, 8 }, 1 } } } },
        news::LinkIs { 5, 6, true, false, true },
        news::DoneToFrame { 3, { bindings::WindowDeed::What::Message, true, "https://example.org", "https://example.com", "", "", 0, { 1, 2, 3 }, {} } },
        news::FrameIs { 3, true },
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
        asks::ExtensionRowChosen { "abcdef", "\"row\"", { "https://example.org/", "https://example.org/a", {}, "words", true } },
        asks::InjectionTaken { 3 },
        asks::ShowDropped { 4 },
        asks::GoElsewhere { news::Load { "about:settings", news::Load::How::Push, false, {}, true, {}, 3 }, 0, { { "https://example.org", { { "a", "1" }, { "b", "" } } } }, asks::GoElsewhere::Warning::PlainHttp },
        asks::DoToWindow { 5, 6, { bindings::WindowDeed::What::Navigate, false, "https://example.org", std::nullopt, "https://example.com/", "https://example.org/", 2, {}, {} } },
        asks::FrameGoes { 3, 9, "a name", 5, { "https://example.org", "null" } },
        asks::DoToFrame { 3, { bindings::WindowDeed::What::Navigate, true, "https://example.org", std::nullopt, "https://example.com/", "https://example.org/", 0, {}, {} } },
        asks::FrameOver { 3 },
        asks::ToFrame { 3, { 1, 2, 3 }, true },
    });
    // What is asked at the profile's door, and answered.
    door::Question const asked[] { door::OpenArea { "https://example.org" }, door::ChangeArea { "https://example.org", "key", std::nullopt, "https://example.org/a" },
        door::CookiesOf { "https://example.org/a", "https://example.com/" }, door::SetCookie { "https://example.org/a", std::nullopt, "a=b" },
        door::NoteVisit { "https://example.org/", "Title", true }, door::NameVisit { "https://example.org/", "Title" },
        door::SitePermission { "camera", "https://example.org" }, door::CaptureSecret { "https://example.org" },
        door::SaveFile { "a.txt", { 1, 2, 3 }, "blob:1", "https://example.org/", "text/plain" }, door::StartDownload { "https://example.org/a", "", "b" },
        door::Misspelled { U"a wrnog w\u00f6rd" }, door::Spellings { U"wrnog" }, door::AddWord { U"wrnog" }, door::SpellingLanguages {},
        door::ChooseSpelling { false, "de_DE" } };
    for (door::Question const& one : asked) {
        std::vector<std::uint8_t> bytes = door::encode(one);
        CHECK(door::decode_question(bytes.data(), bytes.size()) == one);
        CHECK(!door::decode_question(bytes.data(), bytes.size() - 1));
        bytes.push_back(0);
        CHECK(!door::decode_question(bytes.data(), bytes.size()));
    }
    door::Answer const answered[] { door::Refused {}, door::AreaIs { { { "key", "value" }, { "", "" } }, 7 }, door::AreaTook { true, 8 }, door::CookiesAre { "a=b" }, door::Done {},
        door::PermissionIs { false }, door::SecretIs { "secret" }, door::DownloadIs { 9, "a (1).txt", "" },
        door::MisspelledAre { { { 2, 7 } } }, door::SpellingsAre { { U"wrong", U"wring" } }, door::LanguagesAre { "en_US", { "de_DE", "en_US" } } };
    for (door::Answer const& one : answered) {
        std::vector<std::uint8_t> const bytes = door::encode(one);
        CHECK(door::decode_answer(bytes.data(), bytes.size()) == one);
        CHECK(!door::decode_answer(bytes.data(), bytes.size() - 1));
    }
    std::uint8_t const nowhere[] { 0, 200, 0, 0, 0, 0 }; // a Place of no kind there is
    CHECK(!news::decode(nowhere, sizeof nowhere));
    return sashfold::test::report("test_page_news");
}
