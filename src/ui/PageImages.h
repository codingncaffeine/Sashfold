#pragma once

// The images a page shows: every <img>'s source selected for the viewport
// (srcset, sizes, a <picture>'s <source> elements — see SourceSet.h),
// resolved against the page, fetched through whatever the caller fetches
// with, decoded, and handed to layout by element with the density it was
// chosen at. Formats this engine cannot decode yet leave the element to its
// alt text. Bounded per image, and per page in decoded bytes.

#include "core/AnimatedImage.h"
#include "media/PictureSource.h"
#include "css/Stylesheets.h"
#include "layout/Layout.h"
#include "net/Url.h"
#include "ui/PictureDecodes.h"

#include <cstdint>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::dom {
class Document;
}

namespace sashfold::ui {

// Fetches one image's bytes on the page's behalf; nullopt when it cannot be had.
using ImageFetcher = std::function<std::optional<std::vector<std::uint8_t>>(net::Url const&)>;

// The picture the bytes hold, told by what they begin with (PNG, GIF, JPEG,
// BMP, ICO, SVG), never by what the transport claimed; an ICO gives the
// entry nearest `icon_size` wide, or its largest for zero. Nullopt when no
// decoder here reads them. With `density` given, a small SVG is drawn at
// several times its declared size and the factor is written there: its
// pixels per CSS px, which layout divides out, so a vector picture shown
// large keeps its edges.
std::optional<Bitmap> decode_image_bytes(std::vector<std::uint8_t> const& bytes, int icon_size = 0,
    float* density = nullptr);

// The playing of one picture that moves (an animated GIF, PNG or WebP):
// the frame it shows and when the next is due, by a clock in milliseconds
// that whoever plays it gives. One thread plays it at a time, and any
// thread may ask for the frame: the page's own thread plays it when the
// page paints the picture itself, and a compositor's thread when the
// picture is shown apart from the page's painting, as one of its layers
// (media::PictureSource: ui/PageCompositor.h) — the page then paints the
// picture's place once and a frame costs it nothing.
//
// A step makes a new bitmap and never writes into one already handed out.
// A picture that was not seen for a while goes on from the frame it had,
// shown for its whole time again; one that is late by more than a few
// frames skips ahead by at most eight and goes on from now.
class PlayingPicture final : public media::PictureSource {
public:
    explicit PlayingPicture(AnimatedImage animation);

    int width() const { return m_width; }
    int height() const { return m_height; }
    // Opaque at every frame (AnimatedImage::always_opaque).
    bool always_opaque() const { return m_always_opaque; }

    // The frame it shows now.
    std::shared_ptr<Bitmap const> frame() const;
    bool finished() const;
    // Where the frames it goes on to are counted, one for each new frame
    // shown, whichever thread took it: a host's count of them all.
    void count_into(std::shared_ptr<std::atomic<std::uint64_t>> counter);
    // A host's own word on whether anybody can see the page — its window
    // can be seen and the page is the one in front — read before every
    // frame is taken, by either side, so that it holds from the moment the
    // host says it: while it says no, the clock stands, and starts again
    // at the first look after.
    void watch(std::shared_ptr<std::atomic<bool> const> gate);

    // --- Played by the page's own thread ---------------------------------
    // Takes the frames that have come due at `now`. True when the frame
    // shown is another: frame() is then a new bitmap.
    bool step(double now);
    // Not seen any more: the clock stops, and starts again at the next step.
    void pause();
    // When the next frame is due, by the clock; nothing while it is not
    // being played (before its first step, after a pause, or played out).
    std::optional<double> due_at() const;

    // --- Played as a layer of a compositor's --------------------------------
    // From here on show() plays it, by this clock; `seen` says whether
    // anybody is looking (a picture out of view stands still). Giving no
    // clock hands the playing back to step().
    void play_apart(std::function<double()> clock, bool seen);
    bool plays_apart() const;

    std::shared_ptr<media::ShownPicture const> show() override;
    std::optional<std::chrono::nanoseconds> next_picture_in() const override;
    void set_waker(std::function<void()> waker) override;
    std::string standing() const override;

private:
    bool step_locked(double now);
    void take_frame_locked();

    mutable std::mutex m_mutex;
    AnimatedImage m_animation;
    int m_width = 0;
    int m_height = 0;
    bool m_always_opaque = false;
    std::shared_ptr<media::ShownPicture const> m_shown; // the frame, and its number
    double m_next_at = -1; // by the clock; negative while the clock stands
    std::shared_ptr<std::atomic<std::uint64_t>> m_counter;
    std::function<double()> m_clock; // set while it is played apart
    bool m_seen = false;
    std::shared_ptr<std::atomic<bool> const> m_gate;
    std::function<void()> m_waker;
};

// A picture of a page that moves, as a page holds it: one for each
// address, however many of its elements and styles show it, so all of them
// show the same frame, as they do in every browser. `shown` is the frame
// the page's boxes hold now.
struct MovingPicture {
    std::shared_ptr<PlayingPicture> playing;
    std::shared_ptr<Bitmap const> shown;
    // Shown apart from the page's painting, as a layer of the page's
    // compositor: the page painted its place open and plays nothing; `shown`
    // then stays the bitmap the place was left open for. `placed` once a
    // painting has said where the place is; a picture the painting did not
    // leave open after all (`unplaced` looks) goes back to the page for good.
    bool apart = false;
    bool placed = false;
    int unplaced = 0;
    bool never_apart = false;
};
// By address: a picture's URL as the collectors below key it (an element's
// source serialized whole, a style's url() as the style has it).
using MovingPictures = std::map<std::string, MovingPicture>;

// The frame a moving picture's canvas holds, as a bitmap of its own.
Bitmap frame_of(AnimatedImage const& animation);

// How one pass over a page's pictures is bounded, for a shell that shows
// the page before every picture is in: elements already in `known` are
// left as they are, at most `budget` new sources are fetched in the pass
// (zero is no limit), and `more` is set when elements were left for a
// later pass. An element whose picture could not be had — not fetched,
// too large, or in no format decoded here — is entered with no bitmap, so
// it is never asked for again.
struct ImagePass {
    layout::ImageMap const* known = nullptr;
    std::size_t budget = 0;
    bool* more = nullptr;
    // Whether a picture's source is here to be had without waiting. One that
    // is still on its way — asked for ahead, on another thread — is left
    // for a later pass like one past the budget, and costs none of it; with
    // no such question every source is fetched where it is met.
    std::function<bool(net::Url const&)> arrived;
    // The pictures decoded on the loader's threads as they came: one found
    // there for the bytes fetched is taken, not decoded again.
    PictureDecodes const* decodes = nullptr;
    // Where the pictures that move are kept, for a host that plays them:
    // one met in this pass is entered there, and one already there is
    // taken as it stands now. Without it every picture is its first frame.
    MovingPictures* moving = nullptr;
};

// `media` is the viewport the sources are chosen for. The map returned
// holds this pass's entries only.
layout::ImageMap collect_images(dom::Document const& document, net::Url const* base,
    ImageFetcher const& fetch, css::MediaContext const& media = {}, layout::EmbeddedStates const* embedded = nullptr,
    ImagePass const& pass = {});

// The pictures the styles name as backgrounds (their URLs already
// resolved), fetched once each and decoded, for the painter; bounded per
// pass. Those in `known` are left as they are, and the map returned holds
// the new ones only. `decodes` as for an ImagePass.
// `page` is the document's own URL: a picture of another origin is kept the
// way round its Exif block says whatever image-orientation asks.
// `only`, when given, names the elements whose styles are looked at: the
// ones a caller knows to have changed since it last asked.
// `moving` as for an ImagePass.
layout::BackgroundImages collect_background_images(css::StyleMap const& styles, ImageFetcher const& fetch,
    layout::BackgroundImages const* known = nullptr, PictureDecodes const* decodes = nullptr, net::Url const* page = nullptr,
    std::vector<dom::Element const*> const* only = nullptr, MovingPictures* moving = nullptr);

}
