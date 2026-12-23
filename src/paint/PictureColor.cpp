#include "paint/PictureColor.h"

#include "core/EmbeddedColor.h"
#include "core/Jpeg.h"
#include "paint/Icc.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>

namespace sashfold {

namespace {

// The sRGB curve, which Display P3 shares: 8-bit values to linear light, and
// linear light in 4096 steps back.
std::array<float, 256> const& decode_table()
{
    static std::array<float, 256> const table = [] {
        std::array<float, 256> made {};
        for (std::size_t i = 0; i < 256; ++i)
            made[i] = static_cast<float>(icc::srgb_decode(static_cast<double>(i) / 255.0));
        return made;
    }();
    return table;
}

constexpr std::size_t encode_steps = 4096;
std::array<std::uint8_t, encode_steps + 1> const& encode_table()
{
    static std::array<std::uint8_t, encode_steps + 1> const table = [] {
        std::array<std::uint8_t, encode_steps + 1> made {};
        for (std::size_t i = 0; i <= encode_steps; ++i)
            made[i] = static_cast<std::uint8_t>(std::lround(icc::srgb_encode(static_cast<double>(i) / encode_steps) * 255.0));
        return made;
    }();
    return table;
}

// Linear sRGB to linear Display P3 and back (both D65).
constexpr float srgb_to_p3[9] = { 0.8224621f, 0.1775380f, 0.0f, 0.0331941f, 0.9668058f, 0.0f, 0.0170827f, 0.0723974f, 0.9105199f };
constexpr float p3_to_srgb[9] = { 1.2249401f, -0.2249404f, 0.0f, -0.0420569f, 1.0420571f, 0.0f, -0.0196376f, -0.0786361f, 1.0982735f };

// The picture's pixels (straight alpha) through a profile's transform, the
// device values read by `device` into `channels` floats a pixel.
template<typename Device>
void through(Bitmap& picture, icc::Transform const& transform, Device&& device)
{
    std::size_t const channels = static_cast<std::size_t>(transform.channels());
    std::size_t const width = static_cast<std::size_t>(picture.width());
    std::size_t const height = static_cast<std::size_t>(picture.height());
    auto wide = std::make_shared<Bitmap>(picture);
    wide->wide = nullptr;
    std::shared_ptr<Bitmap const> const stored = std::make_shared<Bitmap const>(*wide);
    std::vector<float> in(width * channels);
    std::vector<std::uint8_t> out(width * 3);
    std::uint8_t* const narrow_pixels = picture.writable_pixels().data();
    std::uint8_t* const wide_pixels = wide->writable_pixels().data();
    for (std::size_t y = 0; y < height; ++y) {
        for (std::size_t x = 0; x < width; ++x)
            device(x, y, in.data() + x * channels);
        transform.to_srgb8(in.data(), width, out.data());
        for (std::size_t x = 0; x < width; ++x)
            std::copy_n(out.data() + x * 3, 3, narrow_pixels + (y * width + x) * 4);
        transform.to_display_p3_8(in.data(), width, out.data());
        for (std::size_t x = 0; x < width; ++x)
            std::copy_n(out.data() + x * 3, 3, wide_pixels + (y * width + x) * 4);
    }
    // A Display P3 profile leaves the wide copy as the file had it: one
    // picture then serves for both.
    picture.unconverted = wide->pixels() == stored->pixels() ? std::shared_ptr<Bitmap const>(wide) : stored;
    picture.wide = std::move(wide);
}

}

void convert_pixels(std::uint8_t* rgba, std::size_t count, PixelSpace from, PixelSpace to, bool premultiplied)
{
    if (from == to)
        return;
    float const* const m = from == PixelSpace::Srgb ? srgb_to_p3 : p3_to_srgb;
    auto const& decode = decode_table();
    auto const& encode = encode_table();
    std::uint8_t last_in[4] = { 0, 0, 0, 0 };
    std::uint8_t last_out[3] = { 0, 0, 0 };
    bool have_last = false;
    for (std::size_t i = 0; i < count; ++i) {
        std::uint8_t* const px = rgba + i * 4;
        std::uint8_t const alpha = px[3];
        if (alpha == 0)
            continue;
        // Flat areas repeat: the last pixel's answer is kept.
        if (have_last && px[0] == last_in[0] && px[1] == last_in[1] && px[2] == last_in[2] && alpha == last_in[3]) {
            std::copy_n(last_out, 3, px);
            continue;
        }
        std::copy_n(px, 4, last_in);
        float c[3];
        for (std::size_t k = 0; k < 3; ++k) {
            std::uint8_t value = px[k];
            if (premultiplied && alpha != 255)
                value = static_cast<std::uint8_t>(std::min(255, (static_cast<int>(value) * 255 + alpha / 2) / alpha));
            c[k] = decode[value];
        }
        for (std::size_t r = 0; r < 3; ++r) {
            float v = m[r * 3] * c[0] + m[r * 3 + 1] * c[1] + m[r * 3 + 2] * c[2];
            v = v > 0 ? (v < 1 ? v : 1) : 0;
            std::uint8_t value = encode[static_cast<std::size_t>(v * encode_steps + 0.5f)];
            if (premultiplied && alpha != 255)
                value = static_cast<std::uint8_t>((static_cast<int>(value) * alpha + 127) / 255);
            px[r] = value;
        }
        std::copy_n(px, 3, last_out);
        have_last = true;
    }
}

void apply_embedded_color(Bitmap& picture, std::vector<std::uint8_t> const& file)
{
    if (picture.width() <= 0 || picture.height() <= 0)
        return;
    EmbeddedColor const color = embedded_color(file);
    if (color.kind == EmbeddedColor::Kind::None || color.kind == EmbeddedColor::Kind::Srgb)
        return;
    std::size_t const count = static_cast<std::size_t>(picture.width()) * static_cast<std::size_t>(picture.height());
    if (color.kind == EmbeddedColor::Kind::DisplayP3) {
        auto wide = std::make_shared<Bitmap>(picture);
        wide->wide = nullptr;
        convert_pixels(picture.writable_pixels().data(), count, PixelSpace::DisplayP3, PixelSpace::Srgb, false);
        picture.unconverted = wide;
        picture.wide = std::move(wide);
        return;
    }
    std::shared_ptr<icc::Profile const> const profile = icc::Profile::parse(color.icc);
    if (!profile)
        return;
    std::shared_ptr<icc::Transform const> const transform = profile->transform(icc::Intent::RelativeColorimetric);
    if (!transform || transform->is_identity())
        return;
    std::uint8_t const* const pixels = picture.pixels().data();
    std::size_t const width = static_cast<std::size_t>(picture.width());
    switch (profile->data_space()) {
    case icc::DataSpace::RGB:
        if (transform->channels() != 3)
            return;
        through(picture, *transform, [pixels, width](std::size_t x, std::size_t y, float* device) {
            std::uint8_t const* const px = pixels + (y * width + x) * 4;
            for (std::size_t k = 0; k < 3; ++k)
                device[k] = static_cast<float>(px[k]) / 255.0f;
        });
        return;
    case icc::DataSpace::Gray:
        if (transform->channels() != 1)
            return;
        through(picture, *transform, [pixels, width](std::size_t x, std::size_t y, float* device) {
            device[0] = static_cast<float>(pixels[(y * width + x) * 4]) / 255.0f;
        });
        return;
    case icc::DataSpace::CMYK: {
        // The inks themselves, which the decoder turned to colors with no
        // profile: read again as they were stored. A picture its Exif block
        // turned is left as the decoder made it.
        if (transform->channels() != 4 || picture.natural.orientation != 1)
            return;
        std::optional<JpegSamples> const inks = decode_jpeg_samples(file);
        if (!inks || inks->components != 4 || inks->width != picture.width() || inks->height != picture.height())
            return;
        std::uint8_t const* const stored = inks->samples.data();
        bool const inverted = inks->adobe; // such a file stores each ink's complement
        through(picture, *transform, [stored, width, inverted](std::size_t x, std::size_t y, float* device) {
            std::uint8_t const* const ink = stored + (y * width + x) * 4;
            for (std::size_t k = 0; k < 4; ++k)
                device[k] = static_cast<float>(inverted ? 255 - ink[k] : ink[k]) / 255.0f;
        });
        return;
    }
    default:
        return;
    }
}

}
