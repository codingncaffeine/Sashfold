#pragma once

// A video's picture as its decoder left it: luma at the picture's size, and
// the two color differences at half of it each way, side by side. A
// compositor on the GPU takes it like this — a third of the bytes of the
// same picture in RGBA — and makes the colors in a shader as it scales the
// picture into its place; nothing on the processor converts it.
//
// A picture decoded by the GPU the window is drawn with need not come to
// the processor at all: the decoder leaves its two planes in pictures of
// the GPU's that the compositor takes over (SharedPlanes), and the bytes
// are fetched only if someone asks for them.
//
// Who needs the painter's RGBA of it all the same (a canvas that draws the
// video, the compositor in software) asks rgba(), which makes it once.

#include "core/Bitmap.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace sashfold::gpu {

class MadePictures; // gpu/MadePictures.h

// A GPU as Vulkan tells one from another: the device and its driver.
struct DeviceIdentity {
    std::array<std::uint8_t, 16> device {};
    std::array<std::uint8_t, 16> driver {};
    bool operator==(DeviceIdentity const&) const = default;
};

// Two pictures on a GPU, one byte a pixel and two, that another Vulkan
// device of the same GPU can take over: each is memory named by a file
// descriptor (Vulkan's opaque kind), with what the taker has to say to
// make the same picture over it. The descriptors are this object's, closed
// with it; a taker duplicates them.
struct SharedPlanes {
    struct Plane {
        int descriptor = -1;
        std::uint64_t allocation_size = 0;
        std::uint32_t memory_type = 0;
        int width = 0;
        int height = 0;
    };
    DeviceIdentity device;
    Plane luma;
    Plane chroma;
    // Where a page had them from, and their numbers there.
    std::shared_ptr<MadePictures> from;
    std::uint64_t luma_number = 0;
    std::uint64_t chroma_number = 0;

    SharedPlanes() = default;
    SharedPlanes(SharedPlanes const&) = delete;
    SharedPlanes& operator=(SharedPlanes const&) = delete;
    ~SharedPlanes();
};

// One picture handed over the same way, its colors in it: red, green, blue
// and alpha, a byte each, premultiplied.
struct SharedImage {
    DeviceIdentity device;
    SharedPlanes::Plane plane;
    std::shared_ptr<MadePictures> from; // as of SharedPlanes
    std::uint64_t number = 0;

    SharedImage() = default;
    SharedImage(SharedImage const&) = delete;
    SharedImage& operator=(SharedImage const&) = delete;
    ~SharedImage();
};

// Another descriptor of the same memory, the caller's to close; -1 for none.
int duplicate_descriptor(int descriptor);

// The GPU whose compositor takes pictures over, when the window is drawn by
// one: a decoder on the same GPU then leaves its pictures there. Said by
// the window's compositor, asked by decoders, from any thread.
void set_shared_picture_taker(std::optional<DeviceIdentity> const& taker);
std::optional<DeviceIdentity> shared_picture_taker();

struct YuvPicture {
    int width = 0;
    int height = 0;
    int chroma_width = 0;
    int chroma_height = 0;
    std::vector<std::uint8_t> luma; // width * height
    std::vector<std::uint8_t> chroma; // chroma_width * 2 * chroma_height: Cb then Cr for each place
    // Both in a block another process shares, in place of the two: all of
    // luma, and chroma after it.
    std::shared_ptr<PixelBlock> block;
    PixelView luma_bytes() const;
    PixelView chroma_bytes() const;
    // Which conversion it is, for who says the picture on to another process
    // (media::YuvColour).
    std::uint8_t matrix = 1;
    bool full_range = false;
    // Red, green and blue each from (Y, Cb, Cr, 1), samples and colors both
    // counted from 0 to 1.
    float to_rgb[3][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } };
    // The same conversion as the decoder's side does it on the processor,
    // into width * height * 4 bytes: the maker's.
    std::function<void(YuvPicture const&, std::span<std::uint8_t>)> convert;

    // The picture where it was decoded, in place of `luma` and `chroma`,
    // which are then empty: it begins at (crop_x, crop_y) of the shared
    // planes' luma. `fetch` brings the two planes to the processor (false
    // when the decoder is gone); have_planes() calls it once.
    std::shared_ptr<SharedPlanes const> on_gpu;
    // Held with the picture: while it is, the decoder writes nothing else
    // into the planes.
    std::shared_ptr<void> lease;
    int crop_x = 0;
    int crop_y = 0;
    std::function<bool(YuvPicture const&, std::vector<std::uint8_t>& luma, std::vector<std::uint8_t>& chroma)> fetch;

    // `luma` and `chroma` hold the picture, fetched from the GPU at the
    // first call if they were left there; from any thread. False when
    // there is nothing to be had.
    bool have_planes() const;
    // The picture in RGBA, made at the first call; from any thread.
    Bitmap const& rgba() const;

private:
    mutable std::once_flag m_fetch_once;
    mutable std::once_flag m_once;
    mutable Bitmap m_rgba { 0, 0 };
};

}
