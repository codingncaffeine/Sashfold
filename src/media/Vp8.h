#pragma once

// VP8 (RFC 6386, "VP8 Data Format and Decoding Guide"), decoded on the
// processor: the web's older royalty-free video, still WebM's on
// Wikimedia Commons and in many an old page. Each frame of a stream is
// handed over in order; a key frame starts the stream and sets its size.
// Written from the RFC: its prose and, where the prose falls short, its
// reference decoder (section 20), which the RFC makes the normative one.

#include "media/Vp9Accelerator.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace sashfold::media {

// The uncompressed part of a frame (RFC 6386 section 9.1, 19.1).
struct Vp8FrameTag {
    bool key_frame = false;
    int version = 0; // 0: six-tap filters, normal loop filter; 1, 2: bilinear; 3: whole pixels
    bool show_frame = false;
    std::uint32_t first_partition_size = 0;
    // Key frames only.
    int width = 0;
    int height = 0;
    int horizontal_scale = 0;
    int vertical_scale = 0;
};
std::optional<Vp8FrameTag> parse_vp8_frame_tag(std::span<std::uint8_t const> frame);

class Vp8Decoder {
public:
    // A picture with more samples than `max_pixels` is refused.
    explicit Vp8Decoder(long long max_pixels = 16384LL * 16384);
    ~Vp8Decoder();
    Vp8Decoder(Vp8Decoder const&) = delete;
    Vp8Decoder& operator=(Vp8Decoder const&) = delete;

    // Decodes one frame. False when it is malformed or needs a key frame
    // not yet seen; the references stay as they were.
    bool decode(std::span<std::uint8_t const> frame);
    // Whether the frame decoded last is one to show (an alternate
    // reference frame is decoded and not shown), and the picture it made,
    // at the stream's size.
    bool shown() const;
    std::optional<Nv12Picture> picture() const;
    // The colour space bit of the last key frame (0: BT.601; 1 is reserved).
    int color_space() const;
    // Forgets the stream: the next frame must be a key frame.
    void reset();

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

}
