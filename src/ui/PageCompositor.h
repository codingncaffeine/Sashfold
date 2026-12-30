#pragma once

// A page's video, shown apart from the page's painting — the first of the
// compositor's layers; a picture that moves (an animated GIF, PNG or WebP)
// is shown the same way, so that a frame of it costs the page nothing. A page paints on its own thread, which its scripts
// keep for as long as they run: a quarter of a second at a time while a
// heavy page starts, seconds now and then. A video whose pictures waited
// for that thread stuttered exactly then. So the page's painting leaves
// each video's place open (paint::paint_page, Bitmap::punch) and says where
// the places are, and a thread of the compositor's own — which runs no
// script and waits for none — puts each picture there the moment it comes
// due by the video's own clock (media::VideoPipeline::show), with whatever
// the page painted over the video laid back over it. What the window's
// thread gets is the page's picture and, for each video, a finished patch
// to put on it: nothing of the work is the window's, and none of it is the
// page's.

#include "core/Bitmap.h"
#include "media/VideoPipeline.h"
#include "paint/Painter.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace sashfold::ui {

// Where a video shows in a page's picture: `rect` is what is seen of it,
// and `drawn` the rectangle its whole frame is scaled into (the two differ
// where something clips the video).
struct VideoLayer {
    Rect rect;
    Rect drawn;
    // Whose pictures show there: a video's pipeline, or a picture that
    // moves (ui/PageImages.h).
    std::shared_ptr<media::PictureSource> video;
    // A video's frame is scaled smoothly, as browsers draw video. A
    // picture's is scaled as the page's painter scales a picture, so that
    // it looks the same shown apart as painted in the page.
    bool smooth = true;
    // Where the picture goes in its place when that is more than the one
    // rectangle `drawn`.
    std::shared_ptr<paint::Placement const> placed = nullptr;
};

// A part of a page's picture made apart from it: a video's frame, scaled
// into its place, under what the page painted over it. Opaque.
//
// Where the window puts its frame together from layers, the patch is not
// made here at all: `bitmap` is none, and the patch names the video's frame
// as it was decoded (`frame`, none before the first) and the rectangle it is
// scaled into (`drawn`), for the window's compositor to scale it there
// under the page's picture, which is open at `rect`.
struct PicturePatch {
    Rect rect;
    std::shared_ptr<Bitmap const> bitmap;
    std::shared_ptr<Bitmap const> frame = nullptr;
    Rect drawn = {};
    // The frame as it was decoded, in place of `frame`, where the pipeline
    // could keep it so: the window's compositor makes its colors.
    std::shared_ptr<gpu::YuvPicture const> decoded = nullptr;
    // With `frame`: where it goes, in place of `drawn`, and what is under it
    // (VideoLayer::placed).
    std::shared_ptr<paint::Placement const> placed = nullptr;
};
using PicturePatches = std::vector<PicturePatch>;

// Makes a patch: into `patch`, which is the size of `rect`, the video's
// `frame` scaled into `drawn` (black where there is no frame yet), and over
// it what `page` — the page's painting, open where the video shows — has
// in `rect`. Both rectangles are in the page's coordinates.
void compose_patch(Bitmap& patch, Bitmap const& page, Rect const& rect, Rect const& drawn, Bitmap const* frame);

// The same, made for many frames over one page's picture: what the page
// painted over the place is read once (`over`), and a frame is then one
// pass over the patch — each of its pixels the frame's that falls there,
// under the page's. `smooth`: weighed between the frame's four pixels
// around it, as a video is scaled; else the nearest, as the painter
// enlarges a picture.
struct PatchOver {
    int width = 0;
    int height = 0;
    // For each pixel of the place, four bytes of each: the page's color
    // weighted by how much of it the page painted there (and 255, the
    // patch's own alpha); and how much of the frame shows through, once for
    // each color (and 0). A patch's byte is then the first plus the frame's
    // byte by the second, the same sum for every byte of a row.
    std::vector<std::uint8_t> weighted;
    std::vector<std::uint8_t> through;
};
PatchOver patch_over(Bitmap const& page, Rect const& rect);
void compose_picture_patch(Bitmap& patch, PatchOver const& over, Rect const& rect, Rect const& drawn, Bitmap const& frame,
    bool smooth = false);
// The same for a picture that lets through what is under it, or that is
// tiled, turned or scaled in its place (paint::Placement).
void compose_placed_patch(Bitmap& patch, PatchOver const& over, paint::Placement const& placed, Bitmap const& frame);
// The patches put on a page's picture that was put at (x, y) of `target`:
// what a reader is shown.
// A patch that was left to the window's compositor is put together here in
// its place, with `page` — the page's picture the patches go on — laid over
// the frame.
void put_patches(Bitmap& target, PicturePatches const& patches, int x, int y, Bitmap const* page = nullptr);

class PageCompositor {
public:
    // A picture to show, said on the compositor's thread: the page as it was
    // painted and the patches that go on it. `page_is_new` when the page's
    // picture is another than the last said, `whole` when that picture came
    // of a whole painting of the page.
    using Publish = std::function<void(std::shared_ptr<Bitmap const> page, std::shared_ptr<PicturePatches const> patches,
        bool page_is_new, bool whole)>;

    // `frames_apart`: the patches are left to the window's compositor
    // (PicturePatch::frame) and none is made here.
    explicit PageCompositor(Publish publish, bool frames_apart = false);
    ~PageCompositor();
    PageCompositor(PageCompositor const&) = delete;
    PageCompositor& operator=(PageCompositor const&) = delete;

    // The page as it was just painted, with its videos' places; from the
    // page's thread, which does not wait.
    void submit(std::shared_ptr<Bitmap const> page, std::vector<VideoLayer> layers, bool whole);
    // Looks at its layers' clocks again now: for a host whose clock is its
    // own and has jumped (a replay's). From any thread.
    void poke();

    struct Counts {
        std::uint64_t published = 0; // pictures said
        std::uint64_t composed = 0; // patches made
        double compose_ms = 0; // spent making them
        double longest_compose_ms = 0;
    };
    Counts counts() const;

private:
    // What wakes the thread, held in common with the pipelines' wakers: a
    // pipeline may call after the compositor is gone.
    struct Signal {
        std::mutex mutex;
        std::condition_variable wake;
        bool poked = false;
        bool stop = false;
    };
    struct Submitted {
        std::shared_ptr<Bitmap const> page;
        std::vector<VideoLayer> layers;
        bool whole = false;
    };
    struct Shown {
        VideoLayer layer;
        std::uint64_t serial = ~std::uint64_t { 0 };
        std::shared_ptr<Bitmap> patch;
        std::shared_ptr<Bitmap const> frame; // where the patches are left to the window
        std::shared_ptr<gpu::YuvPicture const> decoded; // or the frame as it was decoded
        bool said = false;
        // What the page painted over its place, for this page's picture.
        std::shared_ptr<PatchOver const> over = nullptr;
    };

    void run();
    std::shared_ptr<Bitmap> compose(Bitmap const& page, Shown& layer, media::ShownPicture const* shown, bool page_is_new);
    std::shared_ptr<Bitmap> buffer(int width, int height);

    Publish m_publish;
    bool m_frames_apart = false;
    std::shared_ptr<Signal> m_signal = std::make_shared<Signal>();
    std::optional<Submitted> m_submitted; // under the signal's mutex
    std::vector<std::shared_ptr<Bitmap>> m_buffers; // the thread's alone
    mutable std::mutex m_counts_mutex;
    Counts m_counts;
    std::thread m_thread; // last: it starts once everything above is ready
};

}
