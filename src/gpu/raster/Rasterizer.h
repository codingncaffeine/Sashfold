#pragma once

// A display list (paint/DisplayList.h) played on the GPU: the page's
// painting drawn into a picture of the device's by Vulkan, to be shown as a
// layer's texture by whoever composites the frame.
//
// How it is wired into a window:
//   - on the page's thread, paint::record_page(...) makes the list of a
//     page, or of a band of it (the band's size, and an offset of minus
//     where it starts);
//   - on the thread that owns the device, play(list, picture, part) draws
//     the list, or the part of it inside a rectangle, into a picture made
//     with make_picture, whose corner then stands at the part's corner;
//   - the picture's view (view_of) is what a compositor reads as a texture.
//     It is left ready to be read by a shader (layout_shader_read_only),
//     and holds colors premultiplied by their alpha, red first: laid over a
//     frame as it is, not by its alpha a second time. A page's own picture
//     is opaque, for which the two are one.
//
// The rasterizer draws on a device it is lent (the compositor's own, so the
// picture needs no copy to be shown), with pipelines and caches of its own,
// and everything here is called from the one thread that device is used
// from; play() returns when the GPU has finished.
//
// What it draws itself: filled rectangles, openings (Bitmap::punch), runs of
// glyphs from an atlas of the coverage the engine's own rasterizer makes,
// pictures (scaled by the painter's own rule, once, and kept), every one of
// these through rectangle clips and rounded ones, and the groups that are
// laid back at an opacity or as they are, each drawn into a picture of its
// own. Shapes whose pixels the processor's code decides — rounded fills,
// border rings, shadows, tiled pictures and gradients — are drawn once by
// that code into a picture that is kept and laid down by the GPU from then
// on. Everything else is played by the software player into a small picture
// of the item's bounds and drawn as a picture; an item that reads what is
// painted under it (a backdrop filter, a blend mode) has that read back
// from the GPU first. What the software player draws of an item that reads
// nothing under it is kept too, under the bytes of all its pixels come from
// (a group's items among them), so a page painted again, or moved, draws
// again only what changed in it. counts() says which way each kind of item
// went.
//
// The caches — the glyph atlas, the pictures sent, the kept shapes, the
// clips' coverage — live across calls and are held to a budget: what has
// gone longest undrawn goes first.

#include "gpu/YuvPicture.h"
#include "gpu/vulkan/Device.h"
#include "paint/DisplayList.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace sashfold::gpu::raster {

class Rasterizer {
public:
    // Null with `error` saying why. The device outlives the rasterizer.
    static std::unique_ptr<Rasterizer> create(vulkan::Device const& device, std::string& error);
    ~Rasterizer();
    Rasterizer(Rasterizer const&) = delete;
    Rasterizer& operator=(Rasterizer const&) = delete;

    // A picture a list is played into; the rasterizer's until destroyed.
    struct Picture;
    Picture* make_picture(int width, int height);
    // One in memory that another device of the same GPU can take over, and
    // which play() leaves given over to it. Null too when this device cannot
    // (Device::identity).
    Picture* make_shared_picture(int width, int height);
    // What the other device is told of it; null for a picture of this
    // device's only.
    static std::shared_ptr<SharedImage const> shared_of(Picture const& picture);
    // No work that reads it may be under way (play() and the window's
    // compositor both wait for their own).
    void destroy_picture(Picture* picture);
    static vk::VkImage image_of(Picture const& picture);
    static vk::VkImageView view_of(Picture const& picture);
    static int width_of(Picture const& picture);
    static int height_of(Picture const& picture);

    struct Options {
        // Kinds of item (a bit for each DisplayList::Kind) that are played
        // by the software player whatever the rasterizer could do itself:
        // how a difference between the two players is traced to a kind.
        std::uint32_t in_software = 0;
    };

    // Draws what of the list touches `part` into the picture, which is the
    // part's size: the picture's corner is the part's. False when the GPU
    // would not (error() says why; lost() when the device is gone).
    bool play(paint::DisplayList const& list, Picture& into, Rect part, Options const& options);
    bool play(paint::DisplayList const& list, Picture& into, Rect part) { return play(list, into, part, Options {}); }
    // The whole list into a picture of its size.
    bool play(paint::DisplayList const& list, Picture& into) { return play(list, into, Rect { 0, 0, list.width, list.height }); }

    // What the picture holds, as it holds it: premultiplied colors.
    bool read_back(Picture& picture, Bitmap& into);

    std::string const& error() const { return m_error; }
    bool lost() const { return m_lost; }

    // The most the caches may hold, in bytes of pictures on the GPU.
    void set_budget(std::uint64_t bytes) { m_budget = bytes; }

    static constexpr std::size_t kinds = static_cast<std::size_t>(paint::DisplayList::Kind::End) + 1;
    struct Counts {
        // Items by kind and by the way they were drawn, over every play:
        // by the GPU alone; by the GPU from a picture the processor's code
        // drew once and that was kept; by the software player into a
        // picture of the item's own; the same after what lay under the
        // item was read back.
        std::array<std::uint64_t, kinds> drawn {};
        std::array<std::uint64_t, kinds> kept {};
        std::array<std::uint64_t, kinds> software {};
        std::array<std::uint64_t, kinds> read_back {};
        // Of those kept, the ones the processor's code drew this time: what
        // was not found already kept.
        std::array<std::uint64_t, kinds> kept_made {};
        std::uint64_t plays = 0;
        std::uint64_t uploads = 0;
        std::uint64_t uploaded_bytes = 0;
        std::uint64_t texture_bytes = 0; // held now
        std::uint64_t glyphs = 0; // in the atlas now
        double last_play_ms = 0;
    };
    Counts const& counts() const { return m_counts; }

private:
    struct State;
    explicit Rasterizer(vulkan::Device const& device);
    bool start();
    bool fail(char const* what, vk::VkResult result = vk::success);

    vk::Functions const& m_vk;
    std::unique_ptr<State> m_state;
    std::string m_error;
    bool m_lost = false;
    std::uint64_t m_budget = std::uint64_t { 256 } << 20;
    Counts m_counts;
};

}
