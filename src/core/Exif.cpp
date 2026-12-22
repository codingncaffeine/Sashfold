#include "core/Exif.h"

#include "core/Inflate.h"

#include <cstring>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace sashfold {

namespace {

std::uint32_t be32(std::uint8_t const* p)
{
    return static_cast<std::uint32_t>(p[0]) << 24 | static_cast<std::uint32_t>(p[1]) << 16 | static_cast<std::uint32_t>(p[2]) << 8 | p[3];
}

std::uint32_t le32(std::uint8_t const* p)
{
    return static_cast<std::uint32_t>(p[3]) << 24 | static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[1]) << 8 | p[0];
}

// The turn that takes a picture shown by `orientation` back to its stored rows.
int undoing(int orientation)
{
    // Each is its own inverse but the two quarter turns, which undo each other.
    return orientation == 6 ? 8 : orientation == 8 ? 6 : orientation;
}

// The Exif block some image tools leave in a PNG's text: after the
// profile's name and its length in decimal, the bytes in hexadecimal,
// beginning "Exif\0\0" before the TIFF header.
int orientation_of_raw_profile(std::string_view text)
{
    std::size_t at = 0;
    auto const skip_space = [&] {
        while (at < text.size() && (text[at] == ' ' || text[at] == '\n' || text[at] == '\r' || text[at] == '\t'))
            ++at;
    };
    skip_space();
    while (at < text.size() && text[at] != '\n') // the profile's name
        ++at;
    skip_space();
    while (at < text.size() && text[at] >= '0' && text[at] <= '9') // its length
        ++at;
    std::vector<std::uint8_t> block;
    int high = -1;
    for (; at < text.size() && block.size() < 65536; ++at) {
        char const c = text[at];
        int const digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (digit < 0)
            continue;
        if (high < 0) {
            high = digit;
        } else {
            block.push_back(static_cast<std::uint8_t>(high * 16 + digit));
            high = -1;
        }
    }
    std::size_t start = 0;
    if (block.size() >= 6 && std::memcmp(block.data(), "Exif\0\0", 6) == 0)
        start = 6;
    return exif_orientation(block.data() + start, block.size() - start);
}

}

int exif_orientation(std::uint8_t const* tiff, std::size_t size)
{
    if (size < 8)
        return 1;
    bool const little = tiff[0] == 'I' && tiff[1] == 'I';
    if (!little && !(tiff[0] == 'M' && tiff[1] == 'M'))
        return 1;
    auto const u16 = [&](std::size_t at) { return static_cast<std::uint32_t>(little ? tiff[at] | tiff[at + 1] << 8 : tiff[at] << 8 | tiff[at + 1]); };
    auto const u32 = [&](std::size_t at) { return little ? le32(tiff + at) : be32(tiff + at); };
    if (u16(2) != 42)
        return 1;
    std::size_t const directory = u32(4);
    if (directory > size - 2)
        return 1;
    std::size_t const entries = u16(directory);
    for (std::size_t i = 0; i < entries; ++i) {
        std::size_t const entry = directory + 2 + i * 12;
        if (entry + 12 > size)
            return 1;
        if (u16(entry) != 0x0112)
            continue;
        // A SHORT, one of them, held in the entry itself.
        if (u16(entry + 2) != 3 || u32(entry + 4) != 1)
            return 1;
        std::uint32_t const value = u16(entry + 8);
        return value >= 1 && value <= 8 ? static_cast<int>(value) : 1;
    }
    return 1;
}

int jpeg_orientation(std::vector<std::uint8_t> const& bytes)
{
    std::size_t at = 2;
    while (at + 4 <= bytes.size()) {
        if (bytes[at] != 0xFF) {
            ++at;
            continue;
        }
        std::uint8_t const marker = bytes[at + 1];
        if (marker == 0xFF) {
            ++at;
            continue;
        }
        at += 2;
        if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7))
            continue;
        if (marker == 0xD9 || marker == 0xDA)
            break; // the picture's own data: no segment after it is looked for
        if (at + 2 > bytes.size())
            break;
        std::size_t const length = static_cast<std::size_t>(bytes[at]) << 8 | bytes[at + 1];
        if (length < 2 || at + length > bytes.size())
            break;
        if (marker == 0xE1 && length >= 8 + 6 && std::memcmp(bytes.data() + at + 2, "Exif\0\0", 6) == 0)
            return exif_orientation(bytes.data() + at + 8, length - 8);
        at += length;
    }
    return 1;
}

int png_orientation(std::vector<std::uint8_t> const& bytes)
{
    std::size_t at = 8;
    int from_text = 1;
    while (at + 12 <= bytes.size()) {
        std::size_t const length = be32(bytes.data() + at);
        if (length > bytes.size() - at - 12)
            break;
        std::uint8_t const* const type = bytes.data() + at + 4;
        std::uint8_t const* const data = bytes.data() + at + 8;
        if (std::memcmp(type, "eXIf", 4) == 0)
            return exif_orientation(data, length);
        if (std::memcmp(type, "zTXt", 4) == 0 || std::memcmp(type, "tEXt", 4) == 0) {
            static constexpr std::string_view names[] = { "Raw profile type exif", "Raw profile type APP1" };
            for (std::string_view const name : names) {
                if (length <= name.size() + 2 || std::memcmp(data, name.data(), name.size()) != 0 || data[name.size()] != 0)
                    continue;
                if (type[0] == 't') {
                    from_text = orientation_of_raw_profile(
                        std::string_view(reinterpret_cast<char const*>(data) + name.size() + 1, length - name.size() - 1));
                } else if (data[name.size() + 1] == 0) { // the one compression method there is
                    std::vector<std::uint8_t> const packed(data + name.size() + 2, data + length);
                    if (std::optional<std::vector<std::uint8_t>> const text = zlib_decompress(packed, 1u << 20))
                        from_text = orientation_of_raw_profile(std::string_view(reinterpret_cast<char const*>(text->data()), text->size()));
                }
            }
        }
        // What comes after the picture's data is too late to turn it: a
        // reader may have shown its rows by then.
        if (std::memcmp(type, "IDAT", 4) == 0 || std::memcmp(type, "IEND", 4) == 0)
            break;
        at += 12 + length;
    }
    return from_text;
}

int webp_orientation(std::vector<std::uint8_t> const& bytes)
{
    if (bytes.size() < 12 || std::memcmp(bytes.data(), "RIFF", 4) != 0 || std::memcmp(bytes.data() + 8, "WEBP", 4) != 0)
        return 1;
    std::size_t at = 12;
    while (at + 8 <= bytes.size()) {
        std::size_t const length = le32(bytes.data() + at + 4);
        if (length > bytes.size() - at - 8)
            break;
        if (std::memcmp(bytes.data() + at, "EXIF", 4) == 0) {
            std::uint8_t const* data = bytes.data() + at + 8;
            std::size_t size = length;
            if (size >= 6 && std::memcmp(data, "Exif\0\0", 6) == 0) {
                data += 6;
                size -= 6;
            }
            return exif_orientation(data, size);
        }
        at += 8 + length + (length & 1);
    }
    return 1;
}

float png_resolution(std::vector<std::uint8_t> const& bytes)
{
    std::size_t at = 8;
    while (at + 12 <= bytes.size()) {
        std::size_t const length = be32(bytes.data() + at);
        if (length > bytes.size() - at - 12)
            break;
        std::uint8_t const* const type = bytes.data() + at + 4;
        std::uint8_t const* const data = bytes.data() + at + 8;
        if (std::memcmp(type, "pHYs", 4) == 0 && length == 9) {
            std::uint32_t const across = be32(data);
            std::uint32_t const down = be32(data + 4);
            if (data[8] != 1 || across == 0 || across != down)
                return 0;
            return static_cast<float>(static_cast<double>(across) * 0.0254 / 96.0);
        }
        if (std::memcmp(type, "IDAT", 4) == 0 || std::memcmp(type, "IEND", 4) == 0)
            break; // it stands before the picture's data or not at all
        at += 12 + length;
    }
    return 0;
}

float jpeg_resolution(std::vector<std::uint8_t> const& bytes)
{
    // The JFIF segment follows the start marker at once: "JFIF\0", a
    // version, the units (1 per inch, 2 per centimetre), then the two densities.
    if (bytes.size() < 20 || bytes[2] != 0xFF || bytes[3] != 0xE0 || std::memcmp(bytes.data() + 6, "JFIF\0", 5) != 0)
        return 0;
    int const units = bytes[13];
    int const across = bytes[14] << 8 | bytes[15];
    int const down = bytes[16] << 8 | bytes[17];
    if (across == 0 || across != down || (units != 1 && units != 2))
        return 0;
    return units == 1 ? static_cast<float>(across) / 96.0f : static_cast<float>(across) * 2.54f / 96.0f;
}

Bitmap oriented(Bitmap source, int orientation)
{
    if (orientation < 2 || orientation > 8)
        return source;
    int const w = source.width();
    int const h = source.height();
    bool const exchanged = orientation >= 5;
    int const out_w = exchanged ? h : w;
    int const out_h = exchanged ? w : h;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * 4u);
    std::uint8_t const* const in = source.pixels().data();
    for (int y = 0; y < out_h; ++y) {
        for (int x = 0; x < out_w; ++x) {
            // Where in the stored rows the pixel shown at (x, y) is.
            int sx = x;
            int sy = y;
            switch (orientation) {
            case 2: sx = w - 1 - x; break;
            case 3: sx = w - 1 - x; sy = h - 1 - y; break;
            case 4: sy = h - 1 - y; break;
            case 5: sx = y; sy = x; break;
            case 6: sx = y; sy = h - 1 - x; break;
            case 7: sx = w - 1 - y; sy = h - 1 - x; break;
            case 8: sx = w - 1 - y; sy = x; break;
            default: break;
            }
            std::memcpy(pixels.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(out_w) + static_cast<std::size_t>(x)) * 4u,
                in + (static_cast<std::size_t>(sy) * static_cast<std::size_t>(w) + static_cast<std::size_t>(sx)) * 4u, 4);
        }
    }
    Bitmap out(out_w, out_h, std::move(pixels));
    out.natural = source.natural;
    out.natural.orientation = static_cast<std::uint8_t>(orientation);
    return out;
}

std::shared_ptr<Bitmap const> as_stored(std::shared_ptr<Bitmap const> const& shown)
{
    if (!shown || shown->natural.orientation < 2)
        return shown;
    // One stored copy for each turned picture alive, found by the turned one.
    struct Kept {
        std::weak_ptr<Bitmap const> shown;
        std::shared_ptr<Bitmap const> stored;
    };
    static std::mutex guard;
    static std::unordered_map<Bitmap const*, Kept> kept;
    std::lock_guard const lock(guard);
    std::erase_if(kept, [](auto const& entry) { return entry.second.shown.expired(); });
    if (auto const found = kept.find(shown.get()); found != kept.end())
        return found->second.stored;
    Bitmap back = oriented(*shown, undoing(shown->natural.orientation));
    back.natural.orientation = 1;
    auto stored = std::make_shared<Bitmap const>(std::move(back));
    kept.emplace(shown.get(), Kept { shown, stored });
    return stored;
}

}
