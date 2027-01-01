// The bar a download fills (ui/DownloadBar.h): the same times and states draw
// the same picture, it comes to rest when there is nothing to show, and it
// draws nowhere but in the room it is given.

#include "Test.h"

#include "ui/DownloadBar.h"

#include <cmath>

using namespace sashfold;
using namespace sashfold::ui;
using Mood = DownloadBar::Mood;

namespace {

constexpr Color ground = Color::rgb(1, 2, 3);

Bitmap drawn(DownloadBar const& bar, DownloadBarStyle style, Rect room = { 20, 10, 260, 30 })
{
    Bitmap frame(300, 50, ground);
    bar.paint(frame, room, Rect { 40, 20, 220, 14 }, 1, colors_of(style, Color::rgb(0x40, 0x80, 0xf0)), Color::rgb(0x10, 0x10, 0x10), Color::rgb(0x80, 0x80, 0x80));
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

void test_style(DownloadBarStyle style)
{
    DownloadBar often;
    DownloadBar seldom;
    often.set_style(style);
    seldom.set_style(style);
    Bitmap const empty = drawn(often, style);
    CHECK_EQ(different(empty, drawn(seldom, style)), std::size_t { 0 });
    // However often it is asked, its steps are its own.
    often.advance(0, { 0.5f, Mood::Moving }, false);
    seldom.advance(0, { 0.5f, Mood::Moving }, false);
    for (int i = 1; i <= 300; ++i)
        often.advance(i * 10.0, { 0.5f, Mood::Moving }, false);
    seldom.advance(3000, { 0.5f, Mood::Moving }, false);
    Bitmap const half = drawn(often, style);
    CHECK_EQ(different(half, drawn(seldom, style)), std::size_t { 0 });
    CHECK(different(half, empty) > 800);
    CHECK(often.moving(false));
    often.advance(3100, { 0.5f, Mood::Moving }, false);
    CHECK(different(half, drawn(often, style)) > 0);

    // Nothing is drawn out of its room, also as it finishes.
    for (int i = 0; i < 60; ++i) {
        often.advance(3100 + i * 40.0, { 1, Mood::Finished }, false);
        Bitmap const frame = drawn(often, style);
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
    still.set_style(style);
    CHECK(still.advance(0, { 0.25f, Mood::Moving }, true));
    CHECK(!still.moving(true));
    CHECK(!still.advance(1000, { 0.25f, Mood::Moving }, true));
    CHECK(still.advance(1010, { 0.75f, Mood::Moving }, true));
    CHECK(!still.moving(true));

    // What it is told may be nonsense, and the room too small to draw in.
    DownloadBar odd;
    odd.set_style(style);
    for (float const fraction : { -1.0f, 0.0f, 1.0f })
        odd.advance(static_cast<double>(fraction) * 100 + 200, { fraction, Mood::Moving }, false);
    Bitmap tiny(3, 3, ground);
    odd.paint(tiny, { 0, 0, 3, 3 }, { 0, 0, 3, 3 }, 1, colors_of(style, ground), ground, ground);
    odd.paint(tiny, { -50, -50, 200, 200 }, { -40, -4, 120, 14 }, 2, colors_of(style, ground), ground, ground);
}

}

int main()
{
    for (DownloadBarStyle const style : { DownloadBarStyle::Plain, DownloadBarStyle::Ooze, DownloadBarStyle::Snow }) {
        CHECK(download_bar_style_named(name_of(style)) == style);
        test_style(style);
    }
    CHECK(!download_bar_style_named("none"));
    return test::report("test_download_bar");
}
