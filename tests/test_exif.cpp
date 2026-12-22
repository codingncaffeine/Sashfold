#include "Test.h"

#include "core/Bitmap.h"
#include "core/Exif.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// The Exif orientation reader over blocks and files written byte by byte
// here: both byte orders, the tag in a JPEG's APP1 segment and a PNG's eXIf
// chunk (one after the picture's data is too late), the eight turns and
// their undoing, and the resolution a PNG or a JPEG gives for itself.

using namespace sashfold;

namespace {

using Bytes = std::vector<std::uint8_t>;

// A TIFF header and one directory holding the orientation tag alone.
Bytes tiff(bool little, std::uint16_t orientation, std::uint16_t tag = 0x0112)
{
    auto const put16 = [&](Bytes& out, std::uint16_t v) {
        if (little) {
            out.push_back(static_cast<std::uint8_t>(v));
            out.push_back(static_cast<std::uint8_t>(v >> 8));
        } else {
            out.push_back(static_cast<std::uint8_t>(v >> 8));
            out.push_back(static_cast<std::uint8_t>(v));
        }
    };
    auto const put32 = [&](Bytes& out, std::uint32_t v) {
        if (little) {
            put16(out, static_cast<std::uint16_t>(v));
            put16(out, static_cast<std::uint16_t>(v >> 16));
        } else {
            put16(out, static_cast<std::uint16_t>(v >> 16));
            put16(out, static_cast<std::uint16_t>(v));
        }
    };
    Bytes out { static_cast<std::uint8_t>(little ? 'I' : 'M'), static_cast<std::uint8_t>(little ? 'I' : 'M') };
    put16(out, 42);
    put32(out, 8); // the directory follows the header
    put16(out, 1); // one entry
    put16(out, tag);
    put16(out, 3); // SHORT
    put32(out, 1);
    put16(out, orientation);
    put16(out, 0);
    put32(out, 0); // no directory after it
    return out;
}

void chunk(Bytes& out, char const* type, Bytes const& data)
{
    auto const size = static_cast<std::uint32_t>(data.size());
    for (int shift = 24; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(size >> shift));
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    out.insert(out.end(), 4, 0); // the CRC, which this reader does not ask for
}

Bytes png(std::vector<std::pair<char const*, Bytes>> const& chunks)
{
    Bytes out { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    for (auto const& [type, data] : chunks)
        chunk(out, type, data);
    return out;
}

std::string pixels(Bitmap const& bitmap)
{
    std::string out;
    for (int y = 0; y < bitmap.height(); ++y) {
        for (int x = 0; x < bitmap.width(); ++x)
            out += static_cast<char>('a' + bitmap.pixel(x, y).r);
        out += '/';
    }
    return out;
}

void test_blocks()
{
    for (std::uint16_t orientation = 1; orientation <= 8; ++orientation) {
        Bytes const little = tiff(true, orientation);
        Bytes const big = tiff(false, orientation);
        CHECK_EQ(exif_orientation(little.data(), little.size()), static_cast<int>(orientation));
        CHECK_EQ(exif_orientation(big.data(), big.size()), static_cast<int>(orientation));
    }
    // A value outside the eight, another tag, a block cut short, no block.
    Bytes const nine = tiff(true, 9);
    CHECK_EQ(exif_orientation(nine.data(), nine.size()), 1);
    Bytes const other = tiff(false, 6, 0x0113);
    CHECK_EQ(exif_orientation(other.data(), other.size()), 1);
    Bytes const whole = tiff(true, 6);
    CHECK_EQ(exif_orientation(whole.data(), 12), 1);
    CHECK_EQ(exif_orientation(whole.data(), 0), 1);
    Bytes wrong = whole;
    wrong[2] = 43;
    CHECK_EQ(exif_orientation(wrong.data(), wrong.size()), 1);
}

void test_files()
{
    Bytes const block = tiff(false, 6);
    // A JPEG: the start marker, an APP1 segment "Exif\0\0" and the block.
    Bytes jpeg { 0xFF, 0xD8, 0xFF, 0xE1 };
    std::size_t const length = 2 + 6 + block.size();
    jpeg.push_back(static_cast<std::uint8_t>(length >> 8));
    jpeg.push_back(static_cast<std::uint8_t>(length));
    for (char const c : { 'E', 'x', 'i', 'f', '\0', '\0' })
        jpeg.push_back(static_cast<std::uint8_t>(c));
    jpeg.insert(jpeg.end(), block.begin(), block.end());
    jpeg.insert(jpeg.end(), { 0xFF, 0xD9 });
    CHECK_EQ(jpeg_orientation(jpeg), 6);
    CHECK_EQ(jpeg_orientation({ 0xFF, 0xD8, 0xFF, 0xD9 }), 1);
    // A JFIF segment's density: 192 to the inch is two pixels to the px.
    Bytes const jfif { 0xFF, 0xD8, 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 1, 0, 192, 0, 192, 0, 0 };
    CHECK(jpeg_resolution(jfif) > 1.99f && jpeg_resolution(jfif) < 2.01f);
    CHECK(jpeg_resolution(jpeg) == 0);

    // A PNG: the chunk counts before the picture's data and not after it.
    Bytes const early = png({ { "IHDR", Bytes(13, 0) }, { "eXIf", block }, { "IDAT", Bytes(4, 0) }, { "IEND", {} } });
    Bytes const late = png({ { "IHDR", Bytes(13, 0) }, { "IDAT", Bytes(4, 0) }, { "eXIf", block }, { "IEND", {} } });
    CHECK_EQ(png_orientation(early), 6);
    CHECK_EQ(png_orientation(late), 1);
    // The text some writers leave instead: a name, a length, the bytes in hexadecimal.
    std::string raw = "Raw profile type exif";
    raw.push_back('\0');
    raw += "\nexif\n      " + std::to_string(block.size() + 6) + "\n457869660000";
    for (std::uint8_t const byte : block) {
        static constexpr char digits[] = "0123456789abcdef";
        raw += digits[byte >> 4];
        raw += digits[byte & 15];
    }
    Bytes const texted = png({ { "IHDR", Bytes(13, 0) }, { "tEXt", Bytes(raw.begin(), raw.end()) }, { "IDAT", Bytes(4, 0) }, { "IEND", {} } });
    CHECK_EQ(png_orientation(texted), 6);
    // pHYs: 7559 pixels to the metre is 192 to the inch.
    Bytes const phys { 0, 0, 0x1D, 0x87, 0, 0, 0x1D, 0x87, 1 };
    Bytes const dense = png({ { "IHDR", Bytes(13, 0) }, { "pHYs", phys }, { "IDAT", Bytes(4, 0) }, { "IEND", {} } });
    CHECK(png_resolution(dense) > 1.99f && png_resolution(dense) < 2.01f);
    CHECK(png_resolution(early) == 0);
}

void test_turns()
{
    // Three across, two down, every pixel its own letter:  abc / def.
    Bitmap stored(3, 2, Color::rgb(0, 0, 0));
    for (int y = 0; y < 2; ++y) {
        for (int x = 0; x < 3; ++x)
            stored.set_pixel(x, y, Color::rgb(static_cast<std::uint8_t>(y * 3 + x), 0, 0));
    }
    static constexpr char const* shown[] = { "", "abc/def/", "cba/fed/", "fed/cba/", "def/abc/", "ad/be/cf/", "da/eb/fc/", "fc/eb/da/", "cf/be/ad/" };
    for (int orientation = 1; orientation <= 8; ++orientation) {
        Bitmap const turned = oriented(stored, orientation);
        CHECK_EQ(pixels(turned), std::string(shown[orientation]));
        CHECK_EQ(static_cast<int>(turned.natural.orientation), orientation);
        // Taken back, it is the stored picture again; the same one each time it is asked for.
        auto const held = std::make_shared<Bitmap const>(turned);
        std::shared_ptr<Bitmap const> const back = as_stored(held);
        CHECK_EQ(pixels(*back), std::string("abc/def/"));
        CHECK_EQ(static_cast<int>(back->natural.orientation), 1);
        CHECK(as_stored(held) == back);
        CHECK((orientation == 1) == (back == held));
    }
    CHECK(as_stored(nullptr) == nullptr);
}

} // namespace

int main()
{
    test_blocks();
    test_files();
    test_turns();
    return sashfold::test::report("exif");
}
