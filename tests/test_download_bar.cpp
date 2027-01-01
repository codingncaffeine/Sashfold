// The bar a download fills (ui/DownloadBar.h): the same times and states draw
// the same picture, it comes to rest when there is nothing to show, and it
// draws nowhere but in the room it is given.

#include "Test.h"

#include "core/Png.h"
#include "ui/DownloadBar.h"

#include <cmath>
#include <filesystem>
#include <fstream>

using namespace sashfold;
using namespace sashfold::ui;
using Mood = DownloadBar::Mood;

namespace {

constexpr Color ground = Color::rgb(1, 2, 3);

Bitmap drawn(DownloadBar const& bar, Rect room = { 20, 10, 260, 30 })
{
    Bitmap frame(300, 50, ground);
    bar.paint(frame, room, Rect { 40, 20, 220, 14 }, 1, Color::rgb(0x40, 0x80, 0xf0), Color::rgb(0x10, 0x10, 0x10), Color::rgb(0x80, 0x80, 0x80));
    return frame;
}

std::size_t different(Bitmap const& a, Bitmap const& b)
{
    std::size_t count = 0;
    for (int y = 0; y < a.height(); ++y) {
        for (int x = 0; x < a.width(); ++x)
            count += !(a.pixel(x, y) == b.pixel(x, y));
    }
    return count;
}

void test_look(DownloadBarLook const& look)
{
    DownloadBar often;
    DownloadBar seldom;
    often.set_look(look);
    seldom.set_look(look);
    Bitmap const empty = drawn(often);
    CHECK_EQ(different(empty, drawn(seldom)), std::size_t { 0 });
    // However often it is asked, its steps are its own.
    often.advance(0, { 0.5f, Mood::Moving }, false);
    seldom.advance(0, { 0.5f, Mood::Moving }, false);
    for (int i = 1; i <= 300; ++i)
        often.advance(i * 10.0, { 0.5f, Mood::Moving }, false);
    seldom.advance(3000, { 0.5f, Mood::Moving }, false);
    Bitmap const half = drawn(often);
    CHECK_EQ(different(half, drawn(seldom)), std::size_t { 0 });
    CHECK(different(half, empty) > 800);
    CHECK(often.moving(false));
    often.advance(3100, { 0.5f, Mood::Moving }, false);
    CHECK(different(half, drawn(often)) > 0);

    // Nothing is drawn out of its room, also as it finishes.
    for (int i = 0; i < 60; ++i) {
        often.advance(3100 + i * 40.0, { 1, Mood::Finished }, false);
        Bitmap const frame = drawn(often);
        for (int y = 0; y < frame.height(); ++y) {
            for (int x = 0; x < frame.width(); ++x) {
                if (x < 20 || x >= 280 || y < 10 || y >= 40)
                    CHECK(frame.pixel(x, y) == ground);
            }
        }
    }
    // The finish is over after a while, and a pause comes to rest.
    often.advance(9000, { 1, Mood::Finished }, false);
    CHECK(!often.moving(false));
    CHECK(!often.advance(9500, { 1, Mood::Finished }, false));
    seldom.advance(3040, { 0.5f, Mood::Paused }, false);
    CHECK(seldom.moving(false));
    seldom.advance(12000, { 0.5f, Mood::Paused }, false);
    CHECK(!seldom.moving(false));

    // Where less motion is asked for it goes where the download is at once,
    // and then rests.
    DownloadBar still;
    still.set_look(look);
    CHECK(still.advance(0, { 0.25f, Mood::Moving }, true));
    CHECK(!still.moving(true));
    CHECK(!still.advance(1000, { 0.25f, Mood::Moving }, true));
    CHECK(still.advance(1010, { 0.75f, Mood::Moving }, true));
    CHECK(!still.moving(true));

    // What it is told may be nonsense, and the room too small to draw in.
    DownloadBar odd;
    odd.set_look(look);
    for (float const fraction : { -1.0f, 0.0f, 1.0f })
        odd.advance(static_cast<double>(fraction) * 100 + 200, { fraction, Mood::Moving }, false);
    Bitmap tiny(3, 3, ground);
    odd.paint(tiny, { 0, 0, 3, 3 }, { 0, 0, 3, 3 }, 1, ground, ground, ground);
    odd.paint(tiny, { -50, -50, 200, 200 }, { -40, -4, 120, 14 }, 2, ground, ground, ground);
}


// The reader's own: a file that says part of it, a wrong one, a copy and its
// removal, and what may not name a file.
void test_own()
{
    std::filesystem::path const folder = std::filesystem::temp_directory_path() / "sashfold-test-download-bars";
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder / "walker");
    auto const write = [&folder](std::string const& name, std::string const& text) { std::ofstream(folder / name, std::ios::binary) << text; };
    write("mine.json", R"({"name": "Mine", "like": "fire", "colors": {"bright": "#102030"}, "amount": 2, "fill": "waves"})");
    write("wrong.json", R"({"fill": "soup", "pace": 99, "colors": {"deep": "red"}, "sound": 1})");
    write("broken.json", "{");
    write("walker/bar.json", R"({"pictures": {"moving": "walk.png", "height": 20}})");

    std::vector<OwnDownloadBar> const all = own_download_bars(folder.string());
    CHECK_EQ(all.size(), std::size_t { 4 });
    std::optional<OwnDownloadBar> const mine = load_own_download_bar(folder.string(), "mine");
    CHECK(mine && mine->problems.empty() && mine->title == "Mine");
    DownloadBarLook const fire = builtin_download_bar("fire")->look;
    CHECK(mine && mine->look.fill == DownloadBarLook::Fill::Waves && mine->look.particles == fire.particles && mine->look.amount == 2);
    CHECK(mine && mine->look.colors->bright == Color::rgb(0x10, 0x20, 0x30) && mine->look.colors->deep == fire.colors->deep);
    std::optional<OwnDownloadBar> const wrong = load_own_download_bar(folder.string(), "wrong");
    CHECK(wrong && wrong->problems.size() == 4 && wrong->look.fill == DownloadBarLook::Fill::Plain && wrong->look.pace == 1);
    std::optional<OwnDownloadBar> const broken = load_own_download_bar(folder.string(), "broken");
    CHECK(broken && broken->problems.size() == 1);

    // A picture beside its file: not there, which is said; then there, and
    // drawn on the tube where it is asked for.
    std::shared_ptr<DownloadBarKit> kit = make_download_bar_kit("file:walker", std::nullopt, folder.string());
    CHECK(kit->problems.size() == 1 && !kit->pictures.any_at_end());
    Color const red = Color::rgb(0xff, 0, 0);
    std::vector<std::uint8_t> const png = encode_png(Bitmap(10, 10, red));
    write("walker/walk.png", std::string(png.begin(), png.end()));
    kit = make_download_bar_kit("file:walker", std::nullopt, folder.string());
    CHECK(kit->problems.empty() && kit->pictures.any_at_end() && !kit->pictures.any_moving());
    DownloadBar bar;
    bar.set_look(kit->look);
    bar.advance(0, { 0.5f, Mood::Moving }, true);
    Bitmap frame(300, 60, ground);
    for (bool const at_end : { false, true }) {
        bar.paint(frame, { 0, 0, 300, 60 }, { 40, 30, 220, 14 }, 1, ground, ground, ground, &kit->pictures, at_end);
        CHECK_EQ(frame.pixel(150, 20) == red, at_end);
    }

    // A copy says the same as what it is a copy of.
    std::string why_not;
    for (BuiltinDownloadBar const& one : builtin_download_bars()) {
        std::optional<std::string> const id = write_own_download_bar(folder.string(), one.title, one.look, download_bar_colors_of(red), why_not);
        std::optional<OwnDownloadBar> const copy = id ? load_own_download_bar(folder.string(), *id) : std::nullopt;
        CHECK(copy && copy->problems.empty());
        DownloadBarLook same = one.look;
        same.colors = one.look.colors.value_or(download_bar_colors_of(red));
        CHECK(copy && copy->look == same);
        CHECK(id && remove_own_download_bar(folder.string(), *id) && !load_own_download_bar(folder.string(), *id));
    }
    for (std::string_view const id : { "", "..", "../mine", "a/b", "c:\\x", ".hidden" })
        CHECK(!is_download_bar_id(id) && !load_own_download_bar(folder.string(), id) && !remove_own_download_bar(folder.string(), id));
    std::filesystem::remove_all(folder);
}

}

int main()
{
    for (BuiltinDownloadBar const& one : builtin_download_bars()) {
        CHECK(builtin_download_bar(one.id) == &one);
        int const before = test::g_failures;
        test_look(one.look);
        if (test::g_failures != before)
            std::cerr << "  (" << one.id << ")\n";
    }
    CHECK(!builtin_download_bar("none"));
    test_own();
    CHECK_EQ(DownloadBar::haste_of(0), 0.0f);
    CHECK_EQ(DownloadBar::haste_of(1e6), 0.5f);
    CHECK_EQ(DownloadBar::haste_of(1e12), 1.0f);
    return test::report("test_download_bar");
}
