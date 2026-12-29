#pragma once

// WebP decoding (RFC 9649): the RIFF container, simple and extended; lossy
// images, a VP8 key frame (RFC 6386) — the boolean entropy decoder, the
// segment, quantizer and loop-filter headers, intra prediction in 16x16,
// 4x4 and chroma blocks, the token tree, the inverse DCT and Walsh-Hadamard
// transforms and the normal and simple loop filters — turned into RGB with
// the chroma upsampled as libwebp upsamples it, so a picture is the same
// pixels every engine shows; lossless images (VP8L) with their transforms,
// colour cache and meta prefix codes; and the alpha chunk of a lossy image,
// raw or lossless-coded, with its line filters. An animation's frames are
// found without decoding them and decoded one at a time (core/AnimatedImage
// composes them); the still decoder shows its first frame on its canvas.
// Every size and every code is bounded; a stream that ends early is refused.

#include "core/Bitmap.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace sashfold {

std::optional<Bitmap> decode_webp(std::vector<std::uint8_t> const& bytes,
    std::size_t max_pixels = 32u * 1024u * 1024u);
bool looks_like_webp(std::vector<std::uint8_t> const& bytes);

// One frame of an animated WebP (RFC 9649 §2.7.1.1, an ANMF chunk): where
// it lies on the canvas, how long it is shown, whether its area is cleared
// to transparent when the next is due, whether it is laid over what it
// covers or replaces it, and where in the file its own chunks are.
struct WebpFrame {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    std::uint32_t delay_ms = 0; // as written
    bool clear_after = false;
    bool lay_over = true;
    std::size_t offset = 0;
    std::size_t size = 0;
};

struct WebpAnimation {
    int width = 0;
    int height = 0;
    std::uint32_t loops = 0; // how many times it plays; 0 is without end
    std::vector<WebpFrame> frames;
};

// An animated WebP's frames, found without decoding them: nullopt for a
// file that is not one, for a canvas larger than max_pixels, and for a
// frame that reaches off the canvas. A file that stops short keeps the
// frames that came whole.
std::optional<WebpAnimation> scan_webp_animation(std::vector<std::uint8_t> const& bytes,
    std::size_t max_pixels = 32u * 1024u * 1024u);

// One frame's own picture, at its own size; nullopt when its data is
// malformed or is not the size its frame says.
std::optional<Bitmap> decode_webp_frame(std::vector<std::uint8_t> const& bytes, WebpAnimation const& animation,
    std::size_t index);

}
