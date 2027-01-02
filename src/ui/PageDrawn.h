#pragma once

// What a page shows, and how the window is told of it.
//
// A page is painted by its own thread, in time in a process of its own, and
// drawn by the window. What goes from one to the other is a message
// (SaidDrawn): bytes, in which every picture is a number, and beside them the
// blocks of memory the new pictures lie in (ui/PicturePool.h). Nothing is
// copied. A picture the last message named is not sent again, and one a
// message names no more is the window's to let go; the page paints in its
// memory again only when it has heard that.
//
// The reader takes the bytes for the word of a page nobody vouches for: a
// message that is not right in every part is none.

#include "core/Bitmap.h"
#include "gpu/raster/DrawnPicture.h"
#include "ui/PageCompositor.h"
#include "ui/PicturePool.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace sashfold::platform {
class SharedBlock; // platform/SharedMemory.h
}

namespace sashfold::ui {

// Where a box that an animation moves is, over time: at `first_ms` on
// the host's clock and every `step_ms` after, where a point measured
// from the box's own corner lands on the page (three rows of three),
// and how much of the box shows. `repeats`: the samples are one round
// of an animation that never ends, played again and again. A time
// between two samples is read between them; past the last, the last
// holds until the page says more.
struct PlaneMotion {
    double first_ms = 0;
    double step_ms = 0;
    bool repeats = false;
    std::vector<std::array<double, 9>> to_page;
    std::vector<float> opacity;
};
bool plane_at(PlaneMotion const& motion, double now_ms, std::array<double, 9>& to_page, float& opacity);
// Two of those in a row: `inner` first.
std::array<double, 9> planes_joined(std::array<double, 9> const& outer, std::array<double, 9> const& inner);
inline std::array<double, 9> plane_moved(double x, double y) { return { 1, 0, x, 0, 1, y, 0, 0, 1 }; }
// A box shown apart from the page's bands, as the page says it: its
// picture, where the picture's corner lies from the box's own, where
// the box is over time, and what clips it (page px; none: nothing).
struct ShownPlane {
    std::shared_ptr<Bitmap const> picture;
    double offset_x = 0;
    double offset_y = 0;
    std::shared_ptr<PlaneMotion const> motion;
    std::optional<Rect> clip;
    // The picture does not fade towards its edges however much it is
    // enlarged (Bitmap::draw_transformed): a canvas scaled into its box,
    // whose shape the clip cuts.
    bool solid_edges = false;
};

// A box of the page that scrolls, with what is inside it shown apart so
// that the window can move it under a wheel before the page has heard:
// its scrollport and what else clips its contents (page px), where the
// contents' left edge lies, how far it is scrolled and can be, and the
// contents in bands, each by the row of them it starts at. `key` is the
// page's name for the box, which the window only compares.
struct ShownScroller {
    std::uint64_t key = 0;
    Rect port;
    std::optional<Rect> clip;
    int content_x = 0;
    int offset_y = 0;
    int max_y = 0;
    // Sideways, which the window does not do itself: how far the page
    // has it, and how far it goes.
    int offset_x = 0;
    int max_x = 0;
    bool holds_push = false; // its overscroll-behavior keeps a wheel it has no room for
    std::vector<std::pair<int, std::shared_ptr<Bitmap const>>> bands;
    // Its bar, drawn over the contents: the track (empty: it shows
    // none), and the thumb as a picture, where it stands now, with the
    // box not scrolled at all, and with it scrolled all the way.
    Rect track;
    std::shared_ptr<Bitmap const> thumb;
    Rect thumb_now;
    int thumb_first_y = 0;
    int thumb_last_y = 0;
    // And the bar across its foot, where the page has it.
    Rect track_across;
    std::shared_ptr<Bitmap const> thumb_across;
    Rect thumb_across_at;
    // Where the thumb is with the box scrolled to `at`.
    int thumb_y(int at) const
    {
        if (at == offset_y || max_y <= 0)
            return thumb_now.y;
        return thumb_first_y + static_cast<int>(std::lround(static_cast<double>(thumb_last_y - thumb_first_y) * at / max_y));
    }
};

// What the window scrolls on its own while the page's thread is busy
// (async scrolling, as every engine does it): the page painted taller
// than its part of the window, without its fixed boxes, and those boxes
// on a layer of their own that stays where it is. `origin_y` is the
// page's y at the tall picture's top row, `scroll_y` where the page
// stood when it was painted, `wheels_applied` how many of the window's
// wheel steps it had taken by then. Device px throughout.
// A band of a page as it was painted: by the processor, or on the GPU
// the window's frames are put together on.
struct BandPicture {
    std::shared_ptr<Bitmap const> bitmap;
    std::shared_ptr<gpu::raster::DrawnPicture const> drawn;
    int height() const { return bitmap ? bitmap->height() : drawn->height(); }
    std::shared_ptr<Bitmap const> pixels() const { return bitmap ? bitmap : drawn->software(); }
};

struct ScrollPicture {
    // The page around the view without its fixed boxes, in bands of
    // tall_band_rows rows, each by the page row it starts at: a band is
    // never changed once said, so the window may draw it while the
    // page paints the next one.
    std::vector<std::pair<int, BandPicture>> bands;
    std::shared_ptr<Bitmap const> fixed;
    // Where the shell draws the page's pictures as layers (in_layers):
    // what was painted over the page at `scroll_y` and moves with it —
    // the selection, the carets, the find bar's matches — or none; and
    // the scroll bar's thumb, which is then not in `fixed`, with its
    // place in the view.
    std::shared_ptr<Bitmap const> over;
    Rect over_rect; // the part of the view `over` is a picture of
    std::shared_ptr<Bitmap const> thumb;
    Rect thumb_rect;
    // The boxes an animation moves, left out of the bands and shown
    // over them in this order, each where its motion has it at the
    // time: the window goes on moving them while the page is busy.
    // `frame_ms` is the host's time of the page's frame this was
    // painted at.
    std::vector<ShownPlane> planes;
    double frame_ms = 0;
    // The boxes that scroll whose contents are left out of the bands
    // too, shown over them (and under the planes) where each is
    // scrolled to.
    std::vector<ShownScroller> scrollers;
    // Painted so: the bands, the planes, `over`, `fixed` and `thumb`
    // together are all of the page's picture.
    bool in_parts = false;
    // The one band is the view as it stood, its fixed boxes in it (they
    // are tangled with the page): not the window's to scroll.
    bool view_alone = false;
    int origin_y = 0;
    int scroll_y = 0;
    int max_scroll = 0;
    std::uint64_t wheels_applied = 0;
    // Where a wheel is the page's to decide (wheel_regions), page px;
    // or everywhere.
    std::vector<Rect> wheel_regions;
    bool wheel_everywhere = false;
    // The view px at which the page ends and the developer tools begin,
    // which scroll by their own.
    int page_foot = std::numeric_limits<int>::max();
};

// A scrolling box's bar drawn into a picture of the page, the page's corner at
// (x, y) of it, with the box scrolled to `at`: down the side as the painter
// draws the two, then across the foot.
void draw_bar(Bitmap& onto, ShownScroller const& shown, int x, int y, int at);

// The parts laid over one another, as the window lays them, where the page
// stood when it was painted.
void put_together(Bitmap& whole, ScrollPicture const& parts);

// The page's part of the window as one picture: painted so; or, where
// the page was drawn on the GPU in parts, put together of them when
// somebody asks for it (the window draws the parts themselves).
class PagePicture {
public:
    explicit PagePicture(std::shared_ptr<Bitmap const> painted)
        : m_painted(std::move(painted))
    {
    }
    PagePicture(std::shared_ptr<ScrollPicture const> parts, int width, int height, Color background)
        : m_parts(std::move(parts))
        , m_width(width)
        , m_height(height)
        , m_background(background)
    {
    }
    // What it is put together of; null for one painted whole.
    std::shared_ptr<ScrollPicture const> const& parts() const { return m_parts; }
    int width() const { return m_width; }
    int height() const { return m_height; }
    Color background() const { return m_background; }
    std::shared_ptr<Bitmap const> get() const
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (!m_painted) {
            auto whole = std::make_shared<Bitmap>(m_width, m_height, m_background);
            put_together(*whole, *m_parts);
            m_painted = std::move(whole);
        }
        return m_painted;
    }

private:
    mutable std::mutex m_mutex;
    mutable std::shared_ptr<Bitmap const> m_painted;
    std::shared_ptr<ScrollPicture const> m_parts;
    int m_width = 0;
    int m_height = 0;
    Color m_background;
};

// All that is shown of a page.
struct PageDrawn {
    std::shared_ptr<PagePicture const> picture;
    std::shared_ptr<ScrollPicture const> scroll;
    std::shared_ptr<PicturePatches const> patches;
};

// What goes beside a message's bytes, in the order its pictures ask for it. A
// block is a descriptor between processes. What a page's own device drew, or a
// video's decoder left on the GPU, is in memory the window made, and its
// number is all that is said (gpu/MadePictures.h). (A DrawnPicture is the
// window's own device's, and handed over as it is within a process.)
using SentAlong = std::variant<std::shared_ptr<platform::SharedBlock>, std::shared_ptr<gpu::raster::DrawnPicture const>>;

struct SaidDrawn {
    std::vector<std::uint8_t> bytes;
    std::vector<SentAlong> along;
};

// A page's icon as it says it: its size and its pixels, one larger than
// most_icon made smaller; or that it has none. Read, null for none, and
// nothing for bytes that are not an icon.
inline constexpr int most_icon = 512;
std::vector<std::uint8_t> said_icon(Bitmap const* icon);
std::optional<std::shared_ptr<Bitmap const>> read_icon(std::vector<std::uint8_t> const& bytes);

// The page's end. One thread at a time says; the pool and let_go() are for
// any.
class PictureSender {
public:
    PictureSender();
    ~PictureSender();
    PictureSender(PictureSender const&) = delete;
    PictureSender& operator=(PictureSender const&) = delete;

    PicturePool& pool() { return m_pool; }
    SaidDrawn say(PageDrawn const& now);
    // What hears that the window has let a picture go, by its number: to be
    // called from any thread, and after the sender is gone.
    std::function<void(std::uint64_t)> let_go() const;
    // The pictures in blocks, and the video frames left on the GPU, that the
    // window may still draw.
    std::size_t held() const;

    struct Counts {
        std::uint64_t messages = 0;
        std::uint64_t bytes = 0; // of the messages themselves
        std::uint64_t sent = 0; // pictures the window had not seen
        std::uint64_t copied = 0; // of those, painted elsewhere and copied into a block
    };
    Counts const& counts() const { return m_counts; }

private:
    struct Held;
    struct Named;
    PicturePool m_pool;
    std::shared_ptr<Held> m_held;
    std::unique_ptr<Named> m_scroll_named; // what the last scroll picture named
    std::unique_ptr<Named> m_page_named; // and the rest of the last message
    std::shared_ptr<ScrollPicture const> m_scroll;
    std::uint64_t m_last_number = 0;
    // The planes the window has been told of. A decoder lends the same few
    // again and again, and the window takes each over once.
    struct Planes {
        std::weak_ptr<gpu::SharedPlanes const> planes;
        std::uint64_t number = 0;
    };
    std::vector<Planes> m_planes;
    std::uint64_t m_last_planes = 0;
    Counts m_counts;
};

// The window's end.
class PictureReader {
public:
    // `let_go` hears the number of each picture in a block, and of each video
    // frame left on the GPU, when the last who drew from it is done, on
    // whichever thread that is.
    // `made`: where the numbers of pictures in the window's own memory are of.
    explicit PictureReader(std::function<void(std::uint64_t)> let_go, std::shared_ptr<gpu::MadePictures> made = nullptr);
    ~PictureReader();
    PictureReader(PictureReader const&) = delete;
    PictureReader& operator=(PictureReader const&) = delete;

    // Nothing, and nothing changed, for a message that is not right.
    std::optional<PageDrawn> read(SaidDrawn const& said);

private:
    struct Known;
    std::function<void(std::uint64_t)> m_let_go;
    std::shared_ptr<gpu::MadePictures> m_made;
    std::unique_ptr<Known> m_scroll_known;
    std::unique_ptr<Known> m_page_known;
    std::shared_ptr<ScrollPicture const> m_scroll;
    std::uint64_t m_last_number = 0;
    std::unordered_map<std::uint64_t, std::shared_ptr<gpu::SharedPlanes const>> m_planes;
    std::uint64_t m_last_planes = 0;
};

}
