#pragma once

// A frame of the window as a list of layers: pictures and fills, each with
// its place, bottom one first. The shell says what goes where
// (ui::Browser::frame_plan) and paints none of it together; a compositor
// puts the layers on the screen. A page that scrolls is the same pictures
// at other places, so a scroll paints nothing.
//
// compose() is the compositor in software — the bytes the shell's own
// drawing of the same frame gives, and what a compositor on the GPU
// (gpu/vulkan/Compositor.h) is held to.

#include "core/Bitmap.h"
#include "gpu/YuvPicture.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace sashfold::gpu {

namespace raster {
class DrawnPicture; // gpu/raster/DrawnPicture.h
}

struct Layer {
    // The picture; none for a fill of `color` over `clip`.
    std::shared_ptr<Bitmap const> picture;
    // A picture is taken never to change, so a compositor keeps what it
    // made of it for as long as the picture lives. One that is painted on
    // again in place says so with another `version`, and with the part
    // that differs from what the plan before this one showed of it
    // (`changed`, in the picture's own pixels; empty for all of it).
    std::uint64_t version = 0;
    Rect changed;
    // Where the picture's top left corner goes, and what of the frame the
    // layer may touch.
    int x = 0;
    int y = 0;
    Rect clip;
    // When this is not empty the picture is taken as opaque — a video's
    // frame — and scaled into it, each pixel from the four of the picture
    // around its center; `x`, `y` and `blend` are then not read.
    Rect dest;
    // A video's frame as it was decoded, in place of `picture`: scaled into
    // `dest`, its colors made on the way. It is never painted on again, so
    // `version` and `changed` say nothing of it.
    std::shared_ptr<YuvPicture const> yuv;
    // The picture as a plane that is moved, turned, scaled or seen in
    // perspective, in place of `x` and `y`: where a point of it, in its own
    // pixels, lands in the frame (three rows of three, the third dividing
    // the first two). It is read between its pixels with smooth edges and
    // laid over what is under it; `dest` and `blend` are then not read.
    // This is how a box whose transform an animation moves is shown without
    // its page painting it again.
    std::optional<std::array<double, 9>> transform;
    // With `transform`: the picture does not fade out at its edges but runs
    // on a little way past them, its shape being cut by the clip or by a
    // layer above it (Bitmap::draw_transformed's `solid_edges`).
    bool solid_edges = false;
    // A part of a page drawn on the GPU, in place of `picture`: opaque, laid
    // at `x`, `y` as it is, and never painted on again.
    std::shared_ptr<raster::DrawnPicture const> drawn;
    // How much of the layer shows (1: all of it); read with `transform`.
    float opacity = 1;
    // Laid over what is under it by its alpha, or copied as it is.
    bool blend = false;
    Color color;
};

struct FramePlan {
    int width = 0;
    int height = 0;
    Color background;
    std::vector<Layer> layers;
};

// The plan as one picture: `frame` made the plan's size and drawn into.
void compose(FramePlan const& plan, Bitmap& frame);

// A compositor in software that keeps what it was given the way one on the
// GPU keeps its textures: a copy of each picture, made at the first sight
// of it and brought up to date only as the plans say (`version`,
// `changed`). A picture painted on without a word shows here as it was —
// the fault a compositor on the GPU would show, where compose() would
// hide it.
class KeepingCompositor {
public:
    void render(FramePlan const& plan, Bitmap& frame);
    std::size_t kept() const { return m_kept.size(); }

private:
    struct Kept {
        std::weak_ptr<Bitmap const> owner;
        std::shared_ptr<Bitmap> copy;
        std::uint64_t version = 0;
        std::uint64_t used = 0;
    };
    std::map<Bitmap const*, Kept> m_kept;
    std::uint64_t m_frames = 0;
};

}
