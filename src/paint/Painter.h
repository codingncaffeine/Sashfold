#pragma once

// Paints a fragment tree into a Bitmap: backgrounds, solid borders, then
// text runs with their decorations. Consumes only fragments, never boxes.

#include "core/Bitmap.h"
#include "layout/Layout.h"
#include "paint/DisplayList.h"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace sashfold::paint {

// Renders the laid-out page, translated by the offset — a scrolled viewport
// paints with offset_y = -scroll. The bitmap must already be sized; the
// canvas background comes from the layout result and fills the whole target.
// `backgrounds` holds the decoded background pictures by URL; without it
// the styles' background images that are pictures paint nothing (gradients
// need no fetch and paint regardless).
// `scrolls` is how far each box that scrolls has had its content moved —
// the shell's live state, and the only thing the painter needs it for is
// where to draw each thumb: the content itself has already been moved on
// the fragments (`layout::apply_scroll`), so the painter draws it where it
// finds it. Without the map no scrollbar is drawn at all, which is what a
// single render of a page is: nothing has been scrolled, and nothing can
// be.
// `pictures`, when given, gets where each replaced element's picture went in
// the target, clipped as it was drawn: what a host that paints one picture
// again alone — a video's next frame — paints again. `drawn` is the whole
// rectangle the picture is scaled into, of which `rect` is what shows.
// `shown_apart` names the videos' pictures that the host shows itself, from
// a layer under the page's painting: where one would be drawn its place is
// left open instead (Bitmap::punch) — through the same clips, the rounded
// ones too — and everything the page paints over it lies over the opening.
// The target's alpha then says, pixel by pixel, how much of the layer shows.
// How the host is to put a picture in the place left open for it, where
// that is more than one opaque rectangle. All of it is counted from the
// corner of PaintedPicture::rect.
struct Placement {
    // What was painted in the place under the picture, which lets it
    // through or does not fill the place.
    std::shared_ptr<Bitmap const> under;
    bool see_through = false;
    // The picture's tiles: one for each of `across` in each of `down`.
    struct Span {
        int at = 0;
        int size = 0;
    };
    std::vector<Span> across;
    std::vector<Span> down;
    // Or, in place of tiles, where a point of the picture, in its own
    // pixels, goes (gpu::Layer::transform): three rows of three, the last
    // of them 0 0 1.
    std::optional<std::array<double, 9>> transform;
};
struct PaintedPicture {
    Bitmap const* bitmap = nullptr;
    Rect rect;
    Rect drawn;
    std::shared_ptr<Placement const> placed = nullptr;
    // Named in `shown_apart`, and painted with the page after all: it goes
    // where the host could not put it (inside a transformed box that holds
    // more than the picture, say). The rectangles say nothing.
    bool refused = false;
};
// While one is held, the carets of the page's fields are drawn or not as
// it says: the shell blinks them. Per thread, as each page paints on its own.
class CaretsShown {
public:
    explicit CaretsShown(bool shown);
    ~CaretsShown();
    CaretsShown(CaretsShown const&) = delete;
    CaretsShown& operator=(CaretsShown const&) = delete;

private:
    bool m_was;
};

// The page's fixed boxes — those at the root's level that paint over the
// flow (z-index 0 and up) — painted with the rest, left out, or alone on a
// transparent target: the two parts of a picture the window scrolls itself
// (the page moves under the fixed boxes, which stay where they are).
enum class FixedBoxes : std::uint8_t { All, Without, Only };

// Boxes a host shows apart from the page's painting, each as a layer of its
// own that a compositor moves without the page painting anything again — a
// box whose transform or opacity an animation runs. Each is a stacking
// context; the painter leaves out all it paints and says what it found
// where the box would have been.
struct ApartBoxes {
    std::unordered_set<layout::Fragment const*> const* boxes = nullptr;
    // Each box left out, in the order the painter came to them (the order
    // they paint in), with the clip it would have been painted through in
    // the target's pixels, and whether a rounded clip held it besides. A
    // box inside a group that is painted as one (an ancestor's opacity,
    // filter or transform) is not left out and is not here: it cannot be
    // shown apart.
    struct Reached {
        layout::Fragment const* box = nullptr;
        std::optional<Rect> clip;
        bool rounded = false;
        // One of `pictures` in place of a box: which, and the rectangle it
        // would have been scaled into, in the target's pixels.
        Bitmap const* picture = nullptr;
        Rect drawn = {};
    };
    std::vector<Reached>* reached = nullptr;
    // Stacking contexts that are painted as ever and said in `reached` all
    // the same, where they come: the order a set of boxes paints in.
    std::unordered_set<layout::Fragment const*> const* noted = nullptr;
    // The target as it stood when the painter came to `watched`: what lies
    // under that box. With the finished target, it tells whether anything
    // that paints after the box paints where it looked.
    layout::Fragment const* watched = nullptr;
    std::optional<Bitmap>* under = nullptr;
    // Boxes that scroll whose contents the host shows apart, so that the
    // window can move them itself: all that is inside such a box is left
    // out, and its bars with it (the host draws them over the contents,
    // where it has scrolled them to: bar_track_color, bar_thumb_picture);
    // its own background and borders are painted as ever.
    std::unordered_set<layout::Fragment const*> const* scrollers = nullptr;
    // Pictures the host lays over the page itself, each where the page
    // would have drawn it: a canvas, whose every new drawing is then
    // nothing for the page to paint. One is not drawn, and is said in
    // `reached` where the painter came to it. (One that is drawn with its
    // pixels kept sharp, or that is inside a group painted as one, is drawn
    // as ever and is not said: it cannot be shown apart.)
    std::unordered_set<Bitmap const*> const* pictures = nullptr;
    // Pictures drawn as ever and said in `reached` all the same.
    std::unordered_set<Bitmap const*> const* pictures_noted = nullptr;
    // As `watched`, for one of `pictures`.
    Bitmap const* watched_picture = nullptr;
};

// A scroll bar as the painter draws one, for a host that draws it itself: the
// color laid over its track, and its thumb as a picture of that size.
Color bar_track_color();
std::shared_ptr<Bitmap> bar_thumb_picture(int width, int height);

// The scrollport of a box that scrolls, on the page: its padding box.
Rect scrollport_of(layout::Fragment const& box);
// Whether what is inside a box that scrolls can be shown apart at all: it
// moves as one with the box's scrolling — nothing in it is placed against a
// box outside it, stays put on the screen, or sticks.
bool can_scroll_apart(layout::Fragment const& box);
// What is inside a box that scrolls, painted alone on transparency: the part
// of it in `area`, in page coordinates, where the box's scrolling has it
// now. The box is taken for a group of its own, as a compositor takes one,
// and its own clip is not applied. Null for an area that is empty or too
// large to hold.
std::shared_ptr<Bitmap> paint_scroller_contents(layout::LayoutResult const& page, layout::Fragment const& box, Rect area,
    layout::BackgroundImages const* backgrounds = nullptr, layout::ScrollOffsets const* scrolls = nullptr);

void paint_page(Bitmap& target, layout::LayoutResult const& page, float offset_x = 0,
    float offset_y = 0, layout::BackgroundImages const* backgrounds = nullptr,
    layout::ScrollOffsets const* scrolls = nullptr, std::vector<PaintedPicture>* pictures = nullptr,
    std::vector<Bitmap const*> const* shown_apart = nullptr, FixedBoxes fixed_boxes = FixedBoxes::All,
    ApartBoxes const* apart = nullptr);

// A stacking context painted alone, as the plane a compositor moves: all it
// paints, without its own transform and opacity, on transparency. `x` and
// `y` are where the picture's corner lies on the page as it is laid out.
// Nothing for a box that paints nothing, or more than a plane may hold.
struct PaintedPlane {
    std::shared_ptr<Bitmap> picture;
    int x = 0;
    int y = 0;
};
std::optional<PaintedPlane> paint_plane(layout::LayoutResult const& page, layout::Fragment const& root,
    layout::BackgroundImages const* backgrounds = nullptr, layout::ScrollOffsets const* scrolls = nullptr);
// The page rectangle a plane's picture covers, without painting it.
std::optional<Rect> plane_bounds(layout::Fragment const& root);
// Whether a box can be painted as a plane at all: a stacking context that
// neither filters, masks, clips to a path nor blends with what is under it
// (all of which need the page behind it).
bool can_paint_plane(layout::Fragment const& root);

// The same painting as a list (DisplayList.h), for a picture of `width` by
// `height` painted through `clip`: paint_page is this and then `play`. The
// list is recorded on the page's thread, from the layout as it stands, and
// holds nothing of it afterwards: it may be played on any thread, by any
// player, when the layout is gone. A band of a page is recorded as a band
// is painted — the band's size, and an offset of minus where it starts —
// but for its transformed and filtered boxes, which are recorded whole
// when they are not too large (Recorder::keep_groups_whole): a box the GPU
// draws once and keeps is then the same in every band. (paint_page cuts
// them to the picture, which a player that keeps nothing paints faster.)
DisplayList record_page(int width, int height, std::optional<Rect> clip, layout::LayoutResult const& page, float offset_x = 0,
    float offset_y = 0, layout::BackgroundImages const* backgrounds = nullptr, layout::ScrollOffsets const* scrolls = nullptr,
    std::vector<PaintedPicture>* pictures = nullptr, std::vector<Bitmap const*> const* shown_apart = nullptr,
    FixedBoxes fixed_boxes = FixedBoxes::All, ApartBoxes const* apart = nullptr);

// Whether the page has fixed boxes of that kind, and whether they can be
// painted apart: only when nothing else paints over any of them (a
// positioned box with a higher z-index than a fixed one would end up under
// it), else they are tangled with the page and go with it.
enum class FixedApart : std::uint8_t { None, Apart, Tangled };
// `sticky_apart`: sticky_apart_boxes(page), when the caller has them.
FixedApart fixed_apart(layout::LayoutResult const& page, std::unordered_set<layout::Fragment const*> const* sticky_apart = nullptr);
// The sticky boxes that stick to the page itself (no box around one
// scrolls) and paint at the page's own level: painted apart with the fixed
// boxes, as an engine gives each its own layer, since the page moving
// moves them on it.
std::vector<layout::Fragment const*> sticky_apart_boxes(layout::LayoutResult const& page);

// What a painter that keeps bands of the page reads to know whether a band
// still shows the page (paint damage, as an engine's invalidation finds
// it): for each band of `band_rows` page rows from `first_band` on, a
// number folding in every box and run whose ink may fall in it — where it
// is, what it is, its pictures, its control's state, and when its
// element's style last changed (`stamps`, by the host's own clock) — and
// one number for what is painted apart (the fixed boxes and the sticky ones
// given), by where it stands in the view (`scroll_y` down the page): what
// stays where it is on the screen while the page scrolls does not change it. Equal numbers: the band painted then is the band painted now.
//
// `planes` are the boxes shown apart as planes (ApartBoxes), each with a
// number of the host's that moves when the box's own style changes in
// anything but its transform and opacity: nothing of them goes into the
// bands' numbers, and each gets a number of its own for what it paints —
// measured from the box's own corner, and blind to its transform and
// opacity, so that an animation moving it changes no number at all.
//
// `scrollers` are the boxes whose contents are shown apart
// (ApartBoxes::scrollers): what is inside one goes into bands of its own,
// of the same number of rows, counted from `origin_y` — where its contents
// begin on the page as its scrolling has them now — so that scrolling the
// box changes none of them. `seed` starts each of its bands; `mark` goes
// into the box's own number among the page's bands (the host gives its
// scroll offset there, since the box's bars are painted with the page).
struct ScrollerBands {
    std::uint64_t seed = 0;
    std::uint64_t mark = 0;
    float origin_x = 0;
    float origin_y = 0;
    int first_band = 0;
    int band_count = 0;
};
struct BandSignatures {
    std::vector<std::uint64_t> bands;
    std::uint64_t apart = 0;
    std::unordered_map<layout::Fragment const*, std::uint64_t> planes;
    std::unordered_map<layout::Fragment const*, std::vector<std::uint64_t>> scrollers;
};
BandSignatures band_signatures(layout::LayoutResult const& page, int band_rows, int first_band, int band_count,
    std::unordered_map<dom::Element const*, std::uint64_t> const& stamps,
    std::unordered_set<layout::Fragment const*> const& sticky_apart, bool carets_shown, float scroll_y = 0,
    std::unordered_map<layout::Fragment const*, std::uint64_t> const* planes = nullptr,
    std::unordered_map<layout::Fragment const*, ScrollerBands> const* scrollers = nullptr);

// The room a scrollbar takes inside a scrollport, in CSS px — one number
// for both axes, as a desktop engine's default is.
inline constexpr float scrollbar_width = 12;

// Where a box's scrollbars are, in page coordinates: the vertical one down
// the scrollport's right edge, the horizontal one across its bottom. Absent
// when the axis shows no bar — `overflow: auto` with nothing out of sight,
// or `hidden`, which gives a reader no way to reach it. `thumb` is the part
// that moves and that a reader drags; `track` is the whole bar. The shell
// draws these and hit-tests them, and the painter draws them when it is
// given the offsets, so both read the geometry from one place.
struct ScrollbarGeometry {
    Rect track;
    Rect thumb;
};
std::optional<ScrollbarGeometry> vertical_scrollbar(
    layout::Fragment const& box, layout::ScrollOffset offset);
std::optional<ScrollbarGeometry> horizontal_scrollbar(
    layout::Fragment const& box, layout::ScrollOffset offset);

// What a reader is pointing at: the element whose words, picture, control
// or box is uppermost at a page point. The answer comes from walking the
// page in the painter's own order backwards (CSS 2.1 Appendix E), so it is
// by construction the thing drawn on top there — a positioned box over the
// flow it covers, by z-index; a float over the block behind it; a line's
// words over both. A box that is hidden or says `pointer-events: none` is
// passed through to what it covers, and what a clipping box cuts away is
// out of reach. The coordinates are the fragments' own: scrolling has
// already been put on them.
struct PointHit {
    dom::Element const* element = nullptr;
    // The fragment that answered; for words, the one holding their line.
    layout::Fragment const* box = nullptr;
    enum class Part : std::uint8_t { Box, Words, Picture, Control };
    Part part = Part::Box;
};
std::optional<PointHit> hit_test(layout::Fragment const& root, float px, float py);
// The same, and a point on an inline <svg> taken on to the element inside it
// that it hits (svg::element_at), read with these computed styles.
std::optional<PointHit> hit_test(layout::Fragment const& root, float px, float py,
    std::function<css::ComputedStyle const*(dom::Element const&)> const& styles);

// The same walk, where `takes` says of each thing drawn at the point, from
// the top down, whether it is the answer, whatever its pointer-events say.
using TakesPoint = std::function<bool(dom::Element const&, css::ComputedStyle const&, PointHit::Part)>;
std::optional<PointHit> hit_test_by(layout::Fragment const& root, float px, float py, TakesPoint const& takes);

// Whether a box that clips leaves a page point in reach of what it holds:
// its padding box, on the axes it clips. The rule the painter clips by.
bool within_clip(layout::Fragment const& box, float px, float py);

// A gradient drawn over a picture as an image of `width` by `height` from its corner.
void draw_gradient(Bitmap& target, css::Gradient const& gradient, float width, float height);

}
