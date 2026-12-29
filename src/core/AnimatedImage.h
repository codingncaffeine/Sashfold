#pragma once

// A picture that moves: an animated GIF, PNG or WebP. It is held as
// the file's bytes and one canvas — the picture as it now stands — and a
// frame is decoded when it is due, so seventy frames the size of a window's
// header cost one of them in memory, not seventy. The frames are composed the
// way each format says: a GIF's by their disposal and their transparent
// index, an animated PNG's by its dispose and blend operations, an animated
// WebP's by its disposal and blending methods.

#include "core/Bitmap.h"
#include "core/Gif.h"
#include "core/Png.h"
#include "core/Webp.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace sashfold {

class AnimatedImage {
public:
    // nullopt unless the bytes are a GIF, an animated PNG or an animated
    // WebP with more than one frame to show: a picture that does not move
    // is decoded as one.
    static std::optional<AnimatedImage> open(std::vector<std::uint8_t> bytes,
        std::size_t max_pixels = 32u * 1024u * 1024u);
    // Whether the bytes may be such a picture, told from how they begin
    // and without copying them: what a caller asks before it hands a still
    // picture's bytes to open() for nothing.
    static bool may_move(std::vector<std::uint8_t> const& bytes);

    int width() const { return m_canvas.width(); }
    int height() const { return m_canvas.height(); }
    std::size_t frame_count() const { return m_steps.size(); }
    std::size_t frame_index() const { return m_index; }

    // The picture as it now stands: the first frame after open().
    Bitmap const& canvas() const { return m_canvas; }

    // How long the frame now showing is shown, in milliseconds, as browsers
    // play it: a delay of a hundredth of a second or less is a tenth.
    std::uint32_t delay_ms() const;

    // Composes the next frame — the first again after the last, the canvas
    // cleared between plays. False, the canvas left on its last frame, when
    // a file that plays a number of times has played them, or when a frame's
    // data cannot be read.
    bool advance();
    bool finished() const { return m_finished; }

    // The file itself, as it was opened.
    std::vector<std::uint8_t> const& bytes() const { return m_bytes; }

    // Whether the picture is opaque at every frame, told from the file and
    // its first frame alone: the first frame fills the canvas with no clear
    // pixel, no frame is taken away by clearing its area, and the format
    // carries no clearness in the frames after it (a GIF's clear pixels
    // leave what is under them; an animated PNG or WebP must have no alpha).
    // False when it cannot be told.
    bool always_opaque() const { return m_always_opaque; }

private:
    enum class Dispose : std::uint8_t { Keep, Background, Previous };
    struct Step {
        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;
        std::uint32_t delay_ms = 0;
        Dispose dispose = Dispose::Keep;
    };

    AnimatedImage() = default;
    bool draw(std::size_t index);
    bool settle_opaque() const;

    std::vector<std::uint8_t> m_bytes;
    std::optional<GifAnimation> m_gif;
    std::optional<Apng> m_apng;
    std::optional<WebpAnimation> m_webp;
    std::vector<Step> m_steps;
    std::uint32_t m_loops = 0; // 0 is without end
    std::uint32_t m_played = 0;
    std::size_t m_index = 0;
    bool m_finished = false;
    bool m_always_opaque = false;
    Bitmap m_canvas { 1, 1, Color::rgba(0, 0, 0, 0) };
    // What the canvas held under the frame now showing, when that frame is
    // to be taken away again by putting it back.
    Bitmap m_before { 1, 1, Color::rgba(0, 0, 0, 0) };
    bool m_has_before = false;
};

}
