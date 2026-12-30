#include "Test.h"

#include "core/Bitmap.h"

using namespace sashfold;

int main()
{
    // Construction fills every pixel.
    Bitmap bitmap(4, 3, Color::rgb(10, 20, 30));
    CHECK_EQ(bitmap.width(), 4);
    CHECK_EQ(bitmap.height(), 3);
    CHECK_EQ(bitmap.pixels().size(), std::size_t { 4 * 3 * 4 });
    CHECK(bitmap.pixel(0, 0) == Color::rgb(10, 20, 30));
    CHECK(bitmap.pixel(3, 2) == Color::rgb(10, 20, 30));

    // Bounds.
    CHECK(bitmap.contains(0, 0));
    CHECK(bitmap.contains(3, 2));
    CHECK(!bitmap.contains(4, 0));
    CHECK(!bitmap.contains(0, 3));
    CHECK(!bitmap.contains(-1, 0));

    // Out-of-bounds writes are dropped rather than corrupting a neighbour.
    bitmap.set_pixel(-1, 0, Color::rgb(1, 2, 3));
    bitmap.set_pixel(4, 0, Color::rgb(1, 2, 3));
    bitmap.set_pixel(0, -1, Color::rgb(1, 2, 3));
    CHECK(bitmap.pixel(0, 0) == Color::rgb(10, 20, 30));
    CHECK(bitmap.pixel(3, 0) == Color::rgb(10, 20, 30));

    // fill_rect clips to the surface instead of wrapping.
    Bitmap clipped(4, 4, Color::rgb(0, 0, 0));
    clipped.fill_rect(Rect { 2, 2, 10, 10 }, Color::rgb(255, 255, 255));
    CHECK(clipped.pixel(3, 3) == Color::rgb(255, 255, 255));
    CHECK(clipped.pixel(2, 2) == Color::rgb(255, 255, 255));
    CHECK(clipped.pixel(1, 1) == Color::rgb(0, 0, 0));

    clipped.fill_rect(Rect { -2, -2, 4, 4 }, Color::rgb(9, 9, 9));
    CHECK(clipped.pixel(0, 0) == Color::rgb(9, 9, 9));
    CHECK(clipped.pixel(1, 1) == Color::rgb(9, 9, 9));
    CHECK(clipped.pixel(2, 2) == Color::rgb(255, 255, 255));

    // Degenerate rects paint nothing.
    Bitmap untouched(2, 2, Color::rgb(7, 7, 7));
    untouched.fill_rect(Rect { 0, 0, 0, 5 }, Color::rgb(1, 1, 1));
    untouched.fill_rect(Rect { 0, 0, 5, -1 }, Color::rgb(1, 1, 1));
    CHECK(untouched.pixel(0, 0) == Color::rgb(7, 7, 7));

    // Source-over compositing.
    Bitmap blended(3, 1, Color::rgb(255, 255, 255));

    blended.blend_pixel(0, 0, Color::rgba(255, 0, 0, 0)); // fully transparent: no change
    CHECK(blended.pixel(0, 0) == Color::rgb(255, 255, 255));

    blended.blend_pixel(1, 0, Color::rgba(255, 0, 0, 255)); // fully opaque: replace
    CHECK(blended.pixel(1, 0) == Color::rgb(255, 0, 0));

    // Half-transparent red over opaque white lands midway on green and blue and
    // leaves the surface opaque.
    blended.blend_pixel(2, 0, Color::rgba(255, 0, 0, 128));
    Color const mixed = blended.pixel(2, 0);
    CHECK_EQ(static_cast<int>(mixed.a), 255);
    CHECK_EQ(static_cast<int>(mixed.r), 255);
    CHECK_EQ(static_cast<int>(mixed.g), 127);
    CHECK_EQ(static_cast<int>(mixed.b), 127);

    // Compositing onto a fully transparent surface preserves the source colour
    // rather than dragging it toward the cleared black underneath.
    Bitmap transparent(1, 1, Color::rgba(0, 0, 0, 0));
    transparent.blend_pixel(0, 0, Color::rgba(200, 100, 50, 128));
    Color const over_nothing = transparent.pixel(0, 0);
    CHECK_EQ(static_cast<int>(over_nothing.a), 128);
    CHECK_EQ(static_cast<int>(over_nothing.r), 200);
    CHECK_EQ(static_cast<int>(over_nothing.g), 100);
    CHECK_EQ(static_cast<int>(over_nothing.b), 50);

    // A video's frame, scaled smoothly: at its own size it is copied as it is.
    Bitmap frame(3, 2, Color::rgb(0, 0, 0));
    frame.set_pixel(0, 0, Color::rgb(10, 20, 30));
    frame.set_pixel(1, 0, Color::rgb(40, 50, 60));
    frame.set_pixel(2, 1, Color::rgb(70, 80, 90));
    Bitmap copy(3, 2, Color::rgb(255, 255, 255));
    copy.draw_scaled_opaque(frame, Rect { 0, 0, 3, 2 });
    CHECK(copy.pixels() == frame.pixels());

    // At twice the size each pixel mixes the two its centre falls between:
    // black and white become black, a quarter, three quarters, white.
    Bitmap pair(2, 1, Color::rgb(0, 0, 0));
    pair.set_pixel(1, 0, Color::rgb(255, 255, 255));
    Bitmap wide(4, 1, Color::rgb(255, 0, 0));
    wide.draw_scaled_opaque(pair, Rect { 0, 0, 4, 1 });
    CHECK(wide.pixel(0, 0) == Color::rgb(0, 0, 0));
    CHECK(wide.pixel(1, 0) == Color::rgb(64, 64, 64));
    CHECK(wide.pixel(2, 0) == Color::rgb(191, 191, 191));
    CHECK(wide.pixel(3, 0) == Color::rgb(255, 255, 255));

    // Nothing outside the clip is written.
    Bitmap through(4, 1, Color::rgb(255, 0, 0));
    through.set_clip(Rect { 1, 0, 2, 1 });
    through.draw_scaled_opaque(pair, Rect { 0, 0, 4, 1 });
    CHECK(through.pixel(0, 0) == Color::rgb(255, 0, 0));
    CHECK(through.pixel(1, 0) == Color::rgb(64, 64, 64));
    CHECK(through.pixel(3, 0) == Color::rgb(255, 0, 0));

    // Under a rounded clip the inside is written, the corner outside the
    // curve is left, and a pixel the curve crosses is blended by how much
    // of it the shape covers.
    Bitmap rounded(10, 10, Color::rgb(255, 0, 0));
    RoundedRect corners = RoundedRect::of(Rect { 0, 0, 10, 10 });
    corners.top_left_x = corners.top_left_y = corners.top_right_x = corners.top_right_y = 5;
    corners.bottom_right_x = corners.bottom_right_y = corners.bottom_left_x = corners.bottom_left_y = 5;
    rounded.push_round_clip(corners);
    rounded.draw_scaled_opaque(Bitmap(1, 1, Color::rgb(255, 255, 255)), Rect { 0, 0, 10, 10 });
    CHECK(rounded.pixel(0, 0) == Color::rgb(255, 0, 0));
    CHECK(rounded.pixel(5, 5) == Color::rgb(255, 255, 255));
    CHECK(rounded.pixel(5, 0).g > 240 && rounded.pixel(5, 0).g < 255); // the curve bends away from the edge within the pixel
    Color const edge = rounded.pixel(1, 1);
    CHECK(edge.r == 255 && edge.g > 0 && edge.g < 255);

    // The quick ways through fill_rect and draw_scaled write what the slow
    // ones do, pixel for pixel: a translucent color over pixels opaque,
    // half clear and clear is each pixel blended; a picture shown at its
    // own size or larger is each of its pixels blended where it falls.
    {
        // Pixels of every kind, by a rule that needs no random numbers.
        auto const speckled = [](int width, int height, unsigned seed) {
            Bitmap made(width, height, Color::rgba(0, 0, 0, 0));
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    unsigned const n = (static_cast<unsigned>(x) * 73856093u) ^ (static_cast<unsigned>(y) * 19349663u) ^ (seed * 83492791u);
                    unsigned const kind = (n >> 7) % 4;
                    auto const alpha = static_cast<std::uint8_t>(kind == 0 ? 0 : kind == 1 ? 255 : (n >> 11) & 255);
                    made.set_pixel(x, y, Color::rgba(static_cast<std::uint8_t>(n), static_cast<std::uint8_t>(n >> 8),
                        static_cast<std::uint8_t>(n >> 16), alpha));
                }
            }
            return made;
        };
        auto const same = [](Bitmap const& a, Bitmap const& b) {
            if (a.width() != b.width() || a.height() != b.height())
                return false;
            for (int y = 0; y < a.height(); ++y) {
                for (int x = 0; x < a.width(); ++x) {
                    if (!(a.pixel(x, y) == b.pixel(x, y)))
                        return false;
                }
            }
            return true;
        };
        for (std::uint8_t const alpha : { std::uint8_t { 1 }, std::uint8_t { 64 }, std::uint8_t { 128 }, std::uint8_t { 254 } }) {
            Color const color = Color::rgba(200, 30, 90, alpha);
            Bitmap filled = speckled(23, 17, alpha);
            Bitmap one_by_one = filled;
            filled.fill_rect(Rect { 2, 3, 19, 12 }, color);
            for (int y = 3; y < 15; ++y) {
                for (int x = 2; x < 21; ++x)
                    one_by_one.blend_pixel(x, y, color);
            }
            CHECK(same(filled, one_by_one));
        }
        // Enlarged three times and a little more, partly off the target
        // and through a clip: every target pixel is the source pixel its
        // column and row fall on, laid over what was there.
        Bitmap const picture = speckled(9, 7, 5);
        Bitmap scaled = speckled(40, 30, 6);
        Bitmap placed = scaled;
        Rect const where { -4, 2, 31, 25 };
        Rect const clip { 3, 4, 30, 20 };
        scaled.set_clip(clip);
        scaled.draw_scaled(picture, where);
        for (int y = clip.y; y < clip.bottom(); ++y) {
            for (int x = clip.x; x < clip.right(); ++x) {
                if (x < where.x || x >= where.right() || y < where.y || y >= where.bottom() || x >= 40 || y >= 30)
                    continue;
                int const sx = static_cast<int>(static_cast<long long>(x - where.x) * picture.width() / where.width);
                int const sy = static_cast<int>(static_cast<long long>(y - where.y) * picture.height() / where.height);
                placed.blend_pixel(x, y, picture.pixel(sx, sy));
            }
        }
        scaled.set_clip(std::nullopt);
        CHECK(same(scaled, placed));
        // At its own size it is the picture laid over the target.
        Bitmap exact = speckled(9, 7, 8);
        Bitmap laid = exact;
        exact.draw_scaled(picture, Rect { 0, 0, 9, 7 });
        for (int y = 0; y < 7; ++y) {
            for (int x = 0; x < 9; ++x)
                laid.blend_pixel(x, y, picture.pixel(x, y));
        }
        CHECK(same(exact, laid));
    }

    return sashfold::test::report("bitmap");
}
