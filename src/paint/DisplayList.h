#pragma once

// A page's painting as a list of what is drawn, in the order it is drawn:
// the painter walks the laid-out page once and records, and a player draws
// the list — into a Bitmap here (`play`), or on a GPU (gpu/raster).
//
// A list owns all it needs. Pictures, shaped text, gradients and filter
// lists are held through shared pointers, every other value is copied, and
// a glyph names its face, which the font manager keeps for the life of the
// process. Nothing in it points into the DOM, the layout tree or a style
// resolver, and nothing changes once it is recorded: it may be played on
// another thread, any number of times, after the layout it came from is
// gone.
//
// An item is one drawing with its parameters, or the opening of a group: a
// plane of its own that what follows, up to the matching End, is drawn on,
// with what is done to the plane when it is put back (an opacity, filters,
// a mask, a clip path, a blend mode, a transform). Every item carries the
// clip it is drawn through and the pixels it can touch.

#include "core/Bitmap.h"
#include "css/ComputedStyle.h"
#include "css/Transform.h"
#include "svg/Raster.h"
#include "text/ShapedText.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace sashfold::paint {

// One line of a decoration across a run, measured across the line from the
// run's baseline, positive toward the side the descenders point at: where
// the band the line takes begins, how thick each stroke is, and how far the
// whole band reaches (a double or wavy line takes more than one stroke).
struct DecorationBand {
    std::uint8_t line = 0;
    float top = 0;
    float thickness = 1;
    float extent = 1;
    css::DecorationStyle style = css::DecorationStyle::Solid;
    Color color;
    bool from_line_baseline = false;
    // Where along the line it is drawn, from the run's start as a
    // left-to-right line has it, when that is not all along the run.
    struct Stretch {
        float from = 0;
        float to = 0;
    };
    std::optional<Stretch> drawn {};
};

struct DisplayList {
    enum class Kind : std::uint8_t {
        // `bounds` filled with `color`.
        FillRect,
        // rounded[data] filled with `color`, its curves antialiased.
        FillRounded,
        // `bounds` with corners of radius `data`, in whole pixels (the
        // built-in controls' shapes).
        FillRoundRect,
        // `bounds` opened to what is shown behind the picture; as
        // openings[data - 1] says, unless `data` is 0.
        Punch,
        // What lies inside rounded[data] and outside rounded[data + 1], in
        // `color`.
        Ring,
        // border_rings[data]: a border's four sides, each in its style.
        BorderRing,
        // tiles[data]: a picture or a gradient, tiled.
        Tiles,
        // border_images[data].
        BorderImage,
        // shadows[data], outside its box or inside it, in `color`.
        OuterShadow,
        InsetShadow,
        // texts[data]: a run of glyphs with its decorations, in `color`; or
        // the run as a shadow, blurred, in `color`.
        Text,
        TextShadow,
        // pictures[data] scaled into `bounds`.
        Picture,
        // shapes[data]: polygons filled with `color`.
        Shapes,
        // backdrops[data]: what is already painted, through a filter list.
        BackdropFilter,
        // Inside an Apart group: what has been drawn on its plane so far is
        // cut to the group's ink.
        CutToInk,

        // The groups, each with groups[data] and closed by an End.
        // Laid back over what it stands on at an opacity.
        Opacity,
        // Through filters, a clip path, mask layers, an opacity and a blend
        // mode.
        Effects,
        // Through a transform.
        Transform,
        // Painted on nothing and laid over what is there.
        Isolated,
        // A background whose layers blend with one another or are cut to
        // the box's text: the plane the layers are joined on.
        Apart,
        // Inside an Apart group: the text the layers are cut to.
        Ink,
        // Inside an Apart group: one layer, laid on the plane by its mode.
        ApartLayer,
        // After an Effects group's content: one layer of its mask.
        MaskLayer,
        End,
    };
    static constexpr bool is_group(Kind kind) { return kind >= Kind::Opacity && kind < Kind::End; }

    struct Item {
        Kind kind = Kind::FillRect;
        Color color;
        // The clip it is drawn through: clips[clip].
        std::uint32_t clip = 0;
        std::uint32_t data = 0;
        // The pixels it can touch, in the plane it is drawn on, before the
        // clip. A group's are where its plane is put back.
        Rect bounds;
    };

    // A clip: a rectangle, if any, and the rounded shapes every write is
    // faded by, the innermost at round_clips[rounds - 1] (none for 0) and
    // each naming the one around it.
    struct Clip {
        std::optional<Rect> rect;
        std::uint32_t rounds = 0;
    };
    struct RoundClip {
        RoundedRect shape;
        std::uint32_t under = 0;
    };

    struct BorderRing {
        RoundedRect outer;
        // Top, right, bottom, left.
        std::array<css::BorderSide, 4> sides;
    };

    // One image layer of a background or a mask: tiles of `width` by
    // `height` from (start_x, start_y), a step apart, up to the end on each
    // axis. A gradient is cut to `clip`; a picture to the item's clip.
    struct Tiles {
        std::shared_ptr<Bitmap const> picture;
        std::shared_ptr<css::Gradient const> gradient;
        float width = 0;
        float height = 0;
        float start_x = 0;
        float start_y = 0;
        float step_x = 0;
        float step_y = 0;
        float end_x = 0;
        float end_y = 0;
        Rect clip;
    };

    // A border image: the picture, or a gradient painted `width` by
    // `height`, cut in nine; each piece drawn through `to`, stretched or
    // tiled along each axis.
    struct BorderImage {
        struct Run {
            float start = 0;
            float size = 0;
            float step = 0;
            int count = 0;
        };
        struct Piece {
            // The part of the picture.
            int x = 0;
            int y = 0;
            int width = 0;
            int height = 0;
            Rect to;
            Run across;
            Run down;
        };
        std::shared_ptr<Bitmap const> picture;
        std::shared_ptr<css::Gradient const> gradient;
        int width = 0;
        int height = 0;
        std::vector<Piece> pieces;
    };

    // A box shadow, worked over `area`. Outer: `shape` blurred, kept off
    // `box` (the border box). Inset: `box` (the padding box) shaded but for
    // the hole `shape` cuts, blurred; `whole` when the hole is empty.
    struct Shadow {
        RoundedRect shape;
        RoundedRect box;
        Rect area;
        float blur = 0;
        bool whole = false;
        // The columns an outer shadow is kept to, when it is cut at an
        // edge its box carries on past: from `cut_left` to before
        // `cut_right`.
        std::optional<int> cut_left;
        std::optional<int> cut_right;
    };

    // The bands of a run's decorations: the underlines and overlines, drawn
    // under the glyphs, and the line-throughs, drawn over them.
    struct Decorations {
        std::vector<DecorationBand> under;
        std::vector<DecorationBand> through;
        std::vector<DecorationBand::Stretch> skips {}; // the stretches no band is drawn along
    };

    // A run of text as it is drawn: its glyphs as layout shaped them, what
    // of its style the drawing reads, and its decorations. A page has a run
    // for every word, so this is kept small.
    struct GlyphRun {
        struct Style {
            float font_size = 0;
            // Whether a glyph is drawn bold or slanted, by a face that
            // designs every style itself and by one that does not.
            bool bold_designed = false;
            bool bold_synthesized = false;
            bool slant_designed = false;
            bool slant_synthesized = false;
            float text_stroke_width = 0;
            Color stroke_ink;
            css::SkipInk text_decoration_skip_ink = css::SkipInk::Auto;

            bool drawn_bold(bool designed) const { return designed ? bold_designed : bold_synthesized; }
            bool drawn_slant(bool designed) const { return designed ? slant_designed : slant_synthesized; }
            Color text_stroke_ink() const { return stroke_ink; }
        };
        std::shared_ptr<text::ShapedText const> shaped;
        Style style;
        // decorations[decorations - 1]; 0 for a run that wears none.
        std::uint32_t decorations = 0;
        // Moved off its line's baseline (a sub- or superscript).
        bool shifted = false;
        // On a vertical line, its glyphs turned a quarter circle: clockwise
        // unless the line reads upwards.
        bool vertical = false;
        bool clockwise = true;
        // Of a sideways writing mode, whose text is horizontal text turned.
        bool sideways = false;
        // How far its ink can reach from its pen's start: along the line
        // before and after, and across it above and below the baseline.
        float before = 0;
        float after = 0;
        float above = 0;
        float below = 0;
    };

    // A run drawn with its pen starting at `left` along the line, its
    // baseline at `line`. As a shadow (text_shadows[shadow - 1]): drawn
    // apart over an area (the pen's place is then given from the area's
    // corner), blurred, and laid down in the item's color.
    struct Text {
        std::uint32_t run = 0;
        float left = 0;
        float line = 0;
        // The decorations and the outline take the item's color too.
        bool one_ink = false;
        std::uint32_t shadow = 0;
    };
    struct TextShadow {
        Rect area;
        float blur = 0;
    };

    struct Picture {
        std::shared_ptr<Bitmap const> bitmap;
        // A video's frame: opaque, and scaled smoothly.
        bool video = false;
    };

    struct Shapes {
        std::vector<svg::Polygon> polygons;
        Rect limit;
    };

    // A backdrop filter: `read` of what is painted goes through the list
    // and is laid back over `area` within `shape`.
    struct Backdrop {
        RoundedRect shape;
        Rect area;
        Rect read;
        std::shared_ptr<css::FilterList const> filters;
        Color current;
    };

    // An opening whose picture lets through what is under it: `under` is
    // made what was painted over `place` until then, each time the list is
    // played. With an outline, only what lies in it is opened.
    struct Opening {
        Rect place;
        std::shared_ptr<Bitmap> under;
        std::vector<svg::Polygon> outline;
    };

    struct Group {
        // Where the group's plane lies in the plane it is put back on: its
        // items are drawn in the plane's own coordinates.
        Rect area;
        // The End that closes it; for an Effects group, where its content
        // ends and its mask layers begin.
        std::uint32_t end = 0;
        std::uint32_t content_end = 0;
        float alpha = 1;
        css::BlendMode blend = css::BlendMode::Normal;
        // Effects and Transform: painted once on nothing. Otherwise the
        // group is painted over black and over white and read back from
        // the two.
        bool transparent = false;
        std::shared_ptr<css::FilterList const> filter;
        Color current;
        // A clip path: the outline the group is cut to, in the coordinates
        // of the plane it is put back on.
        bool clipped = false;
        bool even_odd = false;
        std::vector<svg::Polygon> outline;
        bool masked = false;
        // Transform: from the plane's coordinates to the target's and back,
        // and the pixels of the target the group can reach.
        css::PlaneTransform to_target;
        css::PlaneTransform from_target;
        Rect shown;
        // MaskLayer: what it lets show before its picture is read (all of
        // it for a reference nothing draws, none of it for no picture), how
        // the picture is read, and how the layer joins those under it.
        enum class Fill : std::uint8_t { Picture, Everything, Nothing };
        Fill fill = Fill::Picture;
        bool luminance = false;
        css::MaskComposite op = css::MaskComposite::Add;
        bool bottom = false;
        // ApartLayer: cut to the group's ink.
        bool cut = false;
    };

    // The size of the picture it was recorded for.
    int width = 0;
    int height = 0;
    std::vector<Item> items;
    std::vector<Clip> clips;
    std::vector<RoundClip> round_clips;
    std::vector<RoundedRect> rounded;
    std::vector<BorderRing> border_rings;
    std::vector<Tiles> tiles;
    std::vector<BorderImage> border_images;
    std::vector<Shadow> shadows;
    std::vector<GlyphRun> runs;
    std::vector<Decorations> decorations;
    std::vector<Text> texts;
    std::vector<TextShadow> text_shadows;
    std::vector<Picture> pictures;
    std::vector<Shapes> shapes;
    std::vector<Backdrop> backdrops;
    std::vector<Opening> openings;
    std::vector<Group> groups;
    // Whether anything in it reads what is painted under it from beyond its
    // own pixels (a backdrop filter): a part of such a list cannot be
    // played alone.
    bool reads_around = false;
    // How many items were recorded when the painter came to the box it was
    // asked to watch (ApartBoxes::watched): what those paint lies under it.
    std::optional<std::size_t> watched;

    // Empties the list and keeps the room its tables have, for the next
    // recording.
    void clear();
};

// What the painter draws on while it records: the calls a Bitmap takes, kept
// as items. It stands for the picture being painted — its size and the clip
// in force are the painter's to read — and, inside a group, for the group's
// plane.
class Recorder {
public:
    Recorder(DisplayList& list, int width, int height, std::optional<Rect> clip);

    int width() const { return m_planes.back().width; }
    int height() const { return m_planes.back().height; }

    std::optional<Rect> const& clip() const { return m_planes.back().clip; }
    void set_clip(std::optional<Rect> clip);
    // Transformed and filtered groups recorded whole, not cut to the
    // picture, when they are not too large (record_page): the same box
    // recorded for pictures that cut it at different rows is then the same
    // group, whose picture a player can keep (gpu::raster::Rasterizer).
    void keep_groups_whole() { m_groups_whole = true; }
    bool groups_whole() const { return m_groups_whole; }
    std::size_t round_clip_depth() const { return m_planes.back().rounds.size(); }
    void push_round_clip(RoundedRect const& shape);
    void truncate_round_clips(std::size_t depth);

    void fill_rect(Rect rect, Color color);
    void fill_rounded(RoundedRect const& shape, Color color);
    void fill_round_rect(Rect rect, int radius, Color color);
    void punch(Rect rect);
    void punch(Rect rect, DisplayList::Opening opening);
    // Where the next item goes, and what was recorded: for a painter that
    // looks at a group it has just closed.
    std::size_t position() const { return m_list.items.size(); }
    DisplayList const& recorded() const { return m_list; }
    // Makes that group — opened by the item `opened_by`, and the last thing
    // recorded — an opening in its place.
    void open_instead(std::size_t opened_by, DisplayList::Opening opening);
    void ring(RoundedRect const& outer, RoundedRect const& inner, Color color);
    void border_ring(RoundedRect const& outer, std::array<css::BorderSide const*, 4> const& sides);
    void tiles(DisplayList::Tiles tiles);
    void border_image(DisplayList::BorderImage image, Rect whole);
    void outer_shadow(DisplayList::Shadow shadow, Color color);
    void inset_shadow(DisplayList::Shadow shadow, Color color);
    // A run is added once, with the decorations it wears if any, and drawn
    // any number of times.
    std::uint32_t add_run(DisplayList::GlyphRun run, DisplayList::Decorations const* decorations = nullptr);
    void text(std::uint32_t run, float left, float line, Color ink, bool one_ink);
    void text_shadow(std::uint32_t run, float left, float line, Rect area, float blur, Color shade);
    void picture(std::shared_ptr<Bitmap const> bitmap, Rect drawn, bool video);
    void shapes(std::vector<svg::Polygon> polygons, Rect limit, Color color);
    void backdrop_filter(DisplayList::Backdrop backdrop);
    void cut_to_ink();
    // The painter came to the box being watched, for the first time.
    void watched();

    // Opens a group: what is recorded up to end_group is drawn on a plane
    // of the area's size, with no clip to begin with.
    void begin_group(DisplayList::Kind kind, DisplayList::Group group);
    // An Effects group's content is recorded; its mask layers follow.
    void end_content();
    void end_group();

private:
    struct Plane {
        int width = 0;
        int height = 0;
        std::optional<Rect> clip;
        // The rounded clips in force, as indices into the list's, the
        // innermost last.
        std::vector<std::uint32_t> rounds;
        // The list's clip for this state, once an item has needed it.
        std::optional<std::uint32_t> known;
        // The item that opened the plane.
        std::uint32_t opened_by = 0;
    };
    std::uint32_t clip_now();
    void add(DisplayList::Kind kind, Rect bounds, Color color, std::uint32_t data);

    DisplayList& m_list;
    std::vector<Plane> m_planes;
    bool m_groups_whole = false;
};

// Draws the list into a picture of the size it was recorded for, through
// the clip it was recorded through: every item with the pixel code the
// painter has always drawn it with, so the picture is, byte for byte, what
// painting the page straight into it gave. The picture's own clip is put
// back when the list has been played.
void play(DisplayList const& list, Bitmap& target);

// Draws only what touches `part`, and writes nothing outside it: what a
// band or a damage rectangle needs of a list. A list that reads around
// itself (reads_around) is played whole, cut to the part.
void play(DisplayList const& list, Bitmap& target, Rect part);

// The whole of it, with the picture as it stood when the painter came to the
// watched box kept in `under`.
void play(DisplayList const& list, Bitmap& target, std::optional<Bitmap>& under);

// Draws one item of the list — a group with all it holds — into a picture
// whose corner stands at (left, top) of the plane the item was recorded on,
// through the item's own clip, or through none (the player then clips what
// it draws from the picture itself). It is how a player that draws most
// items itself gets the pixels of one it does not. Every shape is worked
// out where it was recorded and only written at its place in the picture,
// so the picture holds the bytes the item draws in place on a picture of
// nothing. (A group at an opacity and a backdrop filter read what they are
// drawn over: the picture must hold that already.)
void play_item(DisplayList const& list, std::size_t index, Bitmap& target, int left, int top, bool through_clip = true);

}
