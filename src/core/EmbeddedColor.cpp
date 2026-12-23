#include "core/EmbeddedColor.h"

#include "core/Inflate.h"

#include <cstddef>
#include <cstring>
#include <map>

namespace sashfold {

namespace {

constexpr std::size_t profile_limit = 16u << 20; // no profile is this large; a file that says so is not believed

std::uint32_t be32(std::uint8_t const* at)
{
    return static_cast<std::uint32_t>(at[0]) << 24 | static_cast<std::uint32_t>(at[1]) << 16 | static_cast<std::uint32_t>(at[2]) << 8
        | static_cast<std::uint32_t>(at[3]);
}

std::uint32_t le32(std::uint8_t const* at)
{
    return static_cast<std::uint32_t>(at[3]) << 24 | static_cast<std::uint32_t>(at[2]) << 16 | static_cast<std::uint32_t>(at[1]) << 8
        | static_cast<std::uint32_t>(at[0]);
}

// PNG (third edition, §11.3.2): the chunks ahead of the first IDAT.
EmbeddedColor png_color(std::vector<std::uint8_t> const& bytes)
{
    EmbeddedColor found;
    std::size_t at = 8;
    while (at + 12 <= bytes.size()) {
        std::uint32_t const length = be32(&bytes[at]);
        if (length > bytes.size() - at - 12)
            break;
        std::uint8_t const* const type = &bytes[at + 4];
        std::uint8_t const* const data = &bytes[at + 8];
        if (std::memcmp(type, "IDAT", 4) == 0 || std::memcmp(type, "IEND", 4) == 0)
            break;
        if (std::memcmp(type, "cICP", 4) == 0 && length == 4) {
            // Primaries, transfer function, matrix (0 in a PNG), full range.
            // The two spaces this engine holds pixels in are named; any
            // other is left to a profile, if one follows.
            bool const srgb_curve = data[1] == 13;
            if (data[0] == 1 && srgb_curve) {
                found.kind = EmbeddedColor::Kind::Srgb;
                return found;
            }
            if (data[0] == 12 && srgb_curve) {
                found.kind = EmbeddedColor::Kind::DisplayP3;
                return found;
            }
        } else if (std::memcmp(type, "sRGB", 4) == 0 && found.kind == EmbeddedColor::Kind::None) {
            found.kind = EmbeddedColor::Kind::Srgb;
        } else if (std::memcmp(type, "iCCP", 4) == 0) {
            // A name of 1 to 79 bytes, a zero, the compression method (0),
            // then the profile as a zlib stream.
            std::size_t name = 0;
            while (name < length && name < 80 && data[name] != 0)
                ++name;
            if (name == 0 || name >= 80 || name + 2 > length || data[name + 1] != 0)
                break;
            std::vector<std::uint8_t> const packed(data + name + 2, data + length);
            std::optional<std::vector<std::uint8_t>> profile = zlib_decompress(packed, profile_limit);
            if (profile && !profile->empty()) {
                found.kind = EmbeddedColor::Kind::Profile;
                found.icc = std::move(*profile);
            }
        }
        at += 12 + static_cast<std::size_t>(length);
    }
    return found;
}

// JPEG: APP2 segments that begin "ICC_PROFILE\0", each with its number and
// the count of them, the profile cut across them in order (ICC.1 Annex B.4).
EmbeddedColor jpeg_color(std::vector<std::uint8_t> const& bytes)
{
    std::map<int, std::vector<std::uint8_t>> parts;
    int count = 0;
    std::size_t total = 0;
    std::size_t at = 2;
    while (at + 4 <= bytes.size()) {
        if (bytes[at] != 0xFF)
            break;
        std::uint8_t const marker = bytes[at + 1];
        if (marker == 0xFF) {
            ++at;
            continue;
        }
        if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) {
            at += 2;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9)
            break; // the scan: every profile segment comes before it
        std::size_t const length = static_cast<std::size_t>(bytes[at + 2]) << 8 | bytes[at + 3];
        if (length < 2 || at + 2 + length > bytes.size())
            break;
        std::uint8_t const* const data = &bytes[at + 4];
        std::size_t const size = length - 2;
        if (marker == 0xE2 && size > 14 && std::memcmp(data, "ICC_PROFILE\0", 12) == 0) {
            int const number = data[12];
            count = data[13];
            if (number >= 1 && !parts.contains(number)) {
                parts[number].assign(data + 14, data + size);
                total += size - 14;
            }
        }
        at += 2 + length;
    }
    EmbeddedColor found;
    if (count == 0 || parts.size() != static_cast<std::size_t>(count) || total > profile_limit)
        return found;
    for (int number = 1; number <= count; ++number) {
        auto const part = parts.find(number);
        if (part == parts.end())
            return EmbeddedColor {};
        found.icc.insert(found.icc.end(), part->second.begin(), part->second.end());
    }
    found.kind = EmbeddedColor::Kind::Profile;
    return found;
}

// WebP (RFC 9649 §2.7): the ICCP chunk of an extended file.
EmbeddedColor webp_color(std::vector<std::uint8_t> const& bytes)
{
    EmbeddedColor found;
    std::size_t at = 12;
    while (at + 8 <= bytes.size()) {
        std::size_t const length = le32(&bytes[at + 4]);
        if (length > bytes.size() - at - 8)
            break;
        if (std::memcmp(&bytes[at], "ICCP", 4) == 0 && length > 0 && length <= profile_limit) {
            found.kind = EmbeddedColor::Kind::Profile;
            found.icc.assign(bytes.begin() + static_cast<std::ptrdiff_t>(at + 8), bytes.begin() + static_cast<std::ptrdiff_t>(at + 8 + length));
            return found;
        }
        at += 8 + length + (length & 1u);
    }
    return found;
}

}

EmbeddedColor embedded_color(std::vector<std::uint8_t> const& bytes)
{
    static constexpr std::uint8_t png[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    if (bytes.size() >= 8 && std::memcmp(bytes.data(), png, 8) == 0)
        return png_color(bytes);
    if (bytes.size() >= 4 && bytes[0] == 0xFF && bytes[1] == 0xD8)
        return jpeg_color(bytes);
    if (bytes.size() >= 16 && std::memcmp(bytes.data(), "RIFF", 4) == 0 && std::memcmp(bytes.data() + 8, "WEBP", 4) == 0)
        return webp_color(bytes);
    return {};
}

}
