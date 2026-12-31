#pragma once

// Block and inline layout: styles + DOM in, an immutable fragment tree
// out, in absolute page coordinates. Paint consumes only fragments.
//
// The architecture rules hold: layout is a pure function of
// style and constraints; fragments are the only output; physical coordinates
// live behind these types until logical ones land.

#include "css/LengthMath.h"
#include "css/ComputedStyle.h"
#include "css/StyleResolver.h"

#include <functional>
#include "layout/Controls.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sashfold::dom {
class Document;
class Element;
class Node;
}

namespace sashfold::text {
class FontStack;
struct ShapedText;
}

namespace sashfold::layout {

// Where the decorations of a run are not simply drawn from its one end to
// its other. Everything is measured along the line from the end of the run
// its line starts at when it reads left to right.
struct RunDecor {
    struct Stretch {
        float from = 0;
        float to = 0;
        bool operator==(Stretch const&) const = default;
    };
    // The spaces no line is drawn along (text-decoration-skip-spaces).
    std::vector<Stretch> skips;
    // One of the run's decorations being inset (text-decoration-inset): the
    // box each comes from, outermost first, and the stretch it is drawn
    // along, which can lie past the run's own ends. Filled in once the whole
    // page is laid out (settle_insets).
    std::vector<void const*> boxes;
    std::vector<Stretch> drawn;
    // The highlight behind selected text (SelectionStyle.h), over the
    // text's own shadows and under the highlight's.
    Color behind = Color::rgba(0, 0, 0, 0);
    bool behind_under_shadows = false;
};

struct TextRun {
    float x = 0; // absolute
    float baseline_y = 0; // absolute
    std::u32string text;
    css::ComputedStyle const* style = nullptr;
    dom::Element const* element = nullptr; // nearest element: hit-testing walks up from here
    text::FontStack const* fonts = nullptr; // the faces the style resolved to; paint draws through them
    float width = 0; // the run's advance, measured glyph by glyph
    // Which way the run reads on the page. A horizontal run advances along
    // +x with its glyphs upright; a vertical one advances down the page —
    // up, in `sideways-lr` — with every glyph turned a quarter circle, and
    // then `x` is the page y its text starts at and `baseline_y` the page x
    // its baseline stands at.
    css::WritingMode mode = css::WritingMode::HorizontalTb;
    // Whether `x` and `baseline_y` have been turned into the page's axes
    // yet. Layout writes them in the frame the run was made in and turns
    // them a quarter circle at a time, so whoever moves a run afterwards
    // has to know which of the two fields is currently the page's x.
    bool swapped = false;
    // A field's placeholder, shown while the field is empty: drawn in the
    // field's own color, dimmed.
    bool placeholder = false;
    // The line box the run was laid out on, numbered in layout order across
    // the page (0 for a run no line made): what a line clamp finds its last
    // kept line by, wherever later steps moved the run.
    std::uint32_t line = 0;
    // The text node the run's characters were taken from, and where in its
    // data (in code points) the first of them was: what turns a point on
    // the page into a place in the document — a caret, a selection, an edit.
    // Character i of the run is code point source_from + i of the node's
    // data, counted from the run's far end when `source_reversed` (a run
    // drawn right to left). Null for text no node holds: generated content,
    // a list marker, a field's value.
    dom::Node const* source = nullptr;
    std::uint32_t source_from = 0;
    bool source_reversed = false;
    // The run's glyphs as layout shaped and measured it (text/ShapedText.h),
    // its clusters indexing the text in reading order — `text` itself, or
    // `text` back to front when `source_reversed`. Null when layout left
    // it to be shaped from `text` (RunGlyphs.h, shaped_of).
    std::shared_ptr<text::ShapedText const> shaped = nullptr;
    // How far the run's baseline lies from its line's own (the root inline
    // box's), toward the side its descenders point at: a sub- or
    // superscript's shift. Decorations a block draws across the line sit at
    // the line's baseline, not the run's (CSS 2.1 §16.3.1).
    float root_shift = 0;
    // The font size of the block whose line it is on, 0 when not known: what
    // the lines a block draws across all of it are measured by.
    float line_font_size = 0;
    // An emphasis mark beside a character: no part of the box of the inline
    // whose text it marks.
    bool is_mark = false;
    // Null for a run whose decorations are drawn all along it.
    std::shared_ptr<RunDecor const> decor = nullptr;
};

// How far something is scrolled, in px along each axis.
struct ScrollOffset {
    float x = 0;
    float y = 0;
};

// Everything a box holds but its children: shared by the tree readers get
// (`Fragment`) and the tree layout builds (`Box`, layout/Box.h), whose
// children are shared, immutable boxes.
struct FragmentData {
    dom::Element const* element = nullptr; // null for anonymous boxes
    css::ComputedStyle const* style = nullptr; // null for anonymous boxes
    // Border box, absolute page coordinates.
    float x = 0;
    float y = 0;
    float width = 0;
    float height = 0;
    std::vector<TextRun> runs; // line content held by this fragment

    // A replaced element's picture, drawn scaled into this box; a null
    // bitmap reserves the space of an image that has not arrived.
    struct ImageBox {
        std::shared_ptr<Bitmap const> bitmap;
        float x = 0;
        float y = 0;
        float width = 0;
        float height = 0;
        // Where the picture itself is drawn when object-fit gives it another
        // shape than the content box above: it is then shown through that
        // box, and what reaches past it is cut off. Unset, the picture is
        // stretched over the box.
        struct Drawn {
            float x = 0;
            float y = 0;
            float width = 0;
            float height = 0;
        };
        std::optional<Drawn> drawn;
        // A video's frame: opaque, and scaled smoothly, as browsers draw
        // video (a picture of an <img> keeps the painter's own filtering).
        bool video = false;
        // image-rendering: crisp-edges or pixelated: each pixel of the
        // picture stays a block of one color however large it is drawn.
        bool crisp = false;
    };
    std::optional<ImageBox> image;

    // A media element's controls (layout/MediaControls.h): the box they
    // fill — an audio element's whole content box, a video's picture —
    // with what they show, written in place by the shell, and the faces
    // and scale the time is written in.
    struct MediaControlsBox {
        float x = 0;
        float y = 0;
        float width = 0;
        float height = 0;
        bool video = false;
        float scale = 1;
        std::shared_ptr<MediaControlsView const> view;
        text::FontStack const* fonts = nullptr;
    };
    std::optional<MediaControlsBox> media_controls;

    // A form control drawn by the painter: its kind, box and state. The
    // text inside is this fragment's runs.
    struct ControlBox {
        ControlKind kind = ControlKind::Text;
        float x = 0;
        float y = 0;
        float width = 0;
        float height = 0;
        bool checked = false;
        bool switched = false; // a check box drawn as a switch
        bool focused = false;
        bool disabled = false;
        // A <button>: its children are laid out and painted as boxes, and
        // the face is only what goes behind them — drawn when the page left
        // the button its built-in look (appearance auto, and no background
        // or border of the page's own), else the box's CSS is all there is.
        bool contents = false;
        bool themed = false;
        std::optional<float> caret_x; // the caret's page x, when focused and editable
        // The author's padding above and below a single line's text: what
        // the caret stands clear of.
        float pad_top = 0;
        float pad_bottom = 0;
        // The page x range of an input method's composing text, shown in
        // the control's own run and underlined by the painter.
        std::optional<std::pair<float, float>> preedit_span;
        // The text of a field whose whole value is selected, line by line:
        // what the painter puts the selection's color behind.
        struct Span {
            float x0 = 0;
            float x1 = 0;
            float top = 0;
            float bottom = 0;
        };
        std::vector<Span> selected;
        std::vector<Span> rules; // the lines between a list box's rows
        // What the page puts behind a list box's rows.
        struct Ground {
            Span box;
            Color color;
        };
        std::vector<Ground> grounds;
        // Where the selection's focus is, page x, while the control has the
        // focus — what an input method is told even when text is selected
        // and no caret is drawn.
        std::optional<float> focus_x;
        // Misspelled words as shown: under each, the spell checker's wavy line.
        std::vector<Span> misspelled;
        // The caret's line, page y (a textarea's caret is one line tall).
        float caret_top = 0;
        float caret_bottom = 0;
        // A focused text control's lines as shown, for the window's hit
        // tests and caret moves: where each starts and ends in the value
        // (code points), its box, and the page x of every boundary between
        // its characters (one more than it has).
        struct TextLine {
            std::size_t from = 0;
            std::size_t to = 0;
            float top = 0;
            float bottom = 0;
            std::vector<float> stops;
        };
        std::vector<TextLine> lines;
        // A field nobody is typing in holds its whole text on one line, cut
        // off where its text area ends: these far in from its left and right
        // edges. `scrolls` when the text is wider, `scrolled` once a script
        // has moved it.
        std::optional<std::pair<float, float>> text_inset;
        bool scrolls = false;
        bool scrolled = false;
        // A file input's button, from its left edge: the face is drawn that
        // wide, its caption in it, and what was chosen beside it.
        float button_width = 0;
        // How many lines a textarea has in all, and how many fit.
        // (A list box's rows likewise, and the first of them shown; its
        // `lines` are those rows, numbered in `from`.)
        std::size_t line_count = 0;
        std::size_t rows_shown = 0;
        std::size_t first_row = 0;
        bool list = false;
        // The pieces of a control the page may style by pseudo-elements,
        // in the order they are drawn: one with a style is drawn as a box of
        // that style, and one without as the engine draws it.
        enum class PartRole : std::uint8_t { Track, Fill, Thumb, Swatch, Button };
        struct Part {
            PartRole role = PartRole::Track;
            Span box;
            std::shared_ptr<css::ComputedStyle const> style;
        };
        std::vector<Part> parts;
        Part const* part(PartRole role) const
        {
            for (Part const& one : parts) {
                if (one.role == role)
                    return &one;
            }
            return nullptr;
        }
        // A slider that stands upright, and one whose low end is at the
        // right or the bottom; where its thumb is between the ends.
        bool upright = false;
        bool backwards = false;
        float position = 0;
        std::pair<float, float> lane { 0, 0 }; // where the thumb's middle goes, along the slider
        bool determinate = true; // a progress bar that says how far it is
        // Where the piece of one that does not is, from one end of its way
        // (0) to the other (1): the host moves it, and no layout is made.
        float busy_at = 0.5f;
        bool indeterminate = false; // a checkbox that is neither on nor off
        std::uint8_t region = 0; // dom::forms::Gauge::Region
        Color swatch; // a color well's
        // The small button at the end of a field: a number's two arrows,
        // what empties a search, what opens a date's calendar.
        enum class SideButton : std::uint8_t { None, Spin, Clear, Calendar, Clock };
        SideButton side = SideButton::None;
        bool side_shown = false; // whether it is drawn, and not just its room kept
        std::vector<Span> ticks; // under a slider, one for each value its list names
    };
    std::optional<ControlBox> control;

    // Out of flow, placed beside or below its siblings' lines; painted
    // after the in-flow boxes at its level.
    bool floating = false;
    // A float in a line-clamp container: where it is cut off, the bottom
    // edge of that container's content box (absolute page y). It adds
    // nothing to what can be scrolled to (css-overflow-4 §6.4.1).
    std::optional<float> cut_bottom;
    // Laid out with breaks in view: clearance or the floats in its way put
    // it lower than the flow would have, and a break may go in that gap
    // (css-break-3 §4.1, class C), so its parent need not follow it into
    // the next column.
    bool gap_above = false;

    // Positioned (relative, absolute, fixed or sticky): painted after the
    // in-flow boxes and floats at its level, in z-index order, negative
    // ones under them.
    bool positioned = false;
    bool out_of_flow = false; // absolute or fixed: only its containing blocks' overflow clips it
    // A piece of an inline box that the box carries on past on that side:
    // the edge is where a line ended, not an edge of the box, and what is
    // drawn outside the box there (a shadow) runs on and is cut at it
    // (css-break-3 §5.4, box-decoration-break: slice).
    bool open_left = false;
    bool open_right = false;
    // position: fixed. Laid against the viewport, which alone clips it,
    // but painted where it stands in the tree: it is kept under the nearest
    // ancestor that forms a stacking context, so a dialog written inside its
    // backdrop is drawn over that backdrop and not beneath it.
    bool fixed = false;
    int z_index = 0;
    // A positioned box with a z-index other than auto: a stacking context,
    // painted as one unit at its level in the parent context; a positioned
    // box with z-index auto paints at level zero but its own positioned
    // descendants belong to the parent context.
    bool stacking_context = false;

    // A transform that does more than move the box along the page
    // (css-transforms-1 §3): what it does to the box's plane, measured from
    // the box's own corner, so that it holds wherever the box is put
    // afterwards. The box and everything in it are laid out as if there
    // were none and are drawn, pointed at and measured through it. Null on
    // a box without one, and on one that is only moved — that one is
    // simply laid where the move puts it.
    std::shared_ptr<css::PlaneTransform const> transform;
    // backface-visibility: hidden on a box turned to show its back: none
    // of it is drawn or answers the pointer.
    bool back_hidden = false;
    // What the anchor functions of a box out of the flow came to, for the
    // style a script reads back; null where it asked none.
    std::shared_ptr<css::AnchorSettled const> anchored;
    // Where an anchored box was put, for the cascade (settle_containers),
    // and which of its element's boxes it is.
    std::shared_ptr<css::AnchorResult const> anchor_result;
    std::uint8_t anchor_box = 0;
    // The ::backdrop of its element, which is not the element's own box.
    bool is_backdrop() const { return anchor_box == 3; }
    // A box placed by an anchor that scrolls (css-anchor-position-1 §3.4):
    // it follows its default anchor as the boxes between that anchor and
    // its own containing block are scrolled — and the page, for a box held
    // to the viewport whose anchor is not. Null on a box that follows none.
    struct AnchorFollow {
        std::vector<dom::Element const*> scrollers;
        // The page's own scroll is one of them: 1 for a box held to the
        // viewport whose anchor is not, -1 for the other way round.
        std::int8_t page = 0;
        bool across = false; // it follows along the page's x
        bool down = false; // and along its y
        // position-visibility: anchors-visible: not shown while the
        // scrollers leave none of the anchor in view.
        dom::Element const* anchor = nullptr;
        css::ComputedStyle const* anchor_style = nullptr; // which of its boxes
        // How far its anchor was scrolled as it was laid out, along the
        // axes it follows: an anchor to other boxes, it has gone as far.
        ScrollOffset scrolled;
        bool hides = false;
        // Placed by more than where the anchor stands (a position area, an
        // anchor-center): laid out again when the anchor is scrolled.
        bool placed = false;
    };
    std::shared_ptr<AnchorFollow const> anchor_follow;
    // How far following has moved the box from where the layout put it.
    float follow_dx = 0;
    float follow_dy = 0;
    // How far what it holds has been scrolled from where the layout put it.
    float contents_dx = 0;
    float contents_dy = 0;
    // On the page's root: where the page is scrolled to.
    float page_scroll_x = 0;
    float page_scroll_y = 0;
    // position-visibility (css-anchor-position-1 §6.6): none of it is drawn
    // or answers the pointer. `force_hidden` as the layout settled it (it
    // overflows, or has no anchor), `anchor_hidden` that or an anchor out
    // of view as things stand.
    bool force_hidden = false;
    bool anchor_hidden = false;
    // How far the sticky pass has moved this box from where the flow put
    // it, so that it can be stuck again against a scrollport that has since
    // moved: the flow position is the box's position less this. Zero on a
    // box that does not stick, and on one whose offsets are satisfied
    // where it stands.
    float sticky_dx = 0;
    float sticky_dy = 0;

    // The margin that reaches through this box's bottom edge from its last
    // in-flow child (CSS 2.1 §8.3.1): the caller joins it with the box's
    // own bottom margin. Zero when the edge lets nothing through.
    float collapsed_bottom = 0;

    // Of a block container that scrolls: how far its flow goes along its
    // block axis, from its border edge there to past the last margin in it.
    std::optional<float> flow_extent;

    // One piece of a box a fragmentation context broke apart (css-break-3
    // §5.4): `before` is how much of the whole box lies above this piece,
    // `whole_height` the whole box's height, so the piece paints as its
    // slice of the whole; `index` counts the pieces from 0.
    struct Slice {
        float before = 0;
        float whole_height = 0;
        std::uint32_t index = 0;
        bool bare = false; // beside a spanner: the piece paints nothing of its own
        // Turned onto the page from a vertical writing mode: the cuts are
        // across the page, not down it, and the pieces may run backwards
        // along that axis (`before` is then on the far side).
        bool across = false;
        bool backwards = false;
        // How far the whole box's near edge is before the piece's, for a
        // piece `extent` long along the axis it was cut on.
        float near(float extent) const { return backwards ? whole_height - before - extent : before; }
    };
    std::optional<Slice> slice;
    // A multi-column container inside another one whose columns were laid
    // out in rows, one in each of the outer columns it reaches: it breaks
    // with the outer columns like any block.
    bool column_rows = false;

    // The rules a multi-column container draws between columns that both
    // hold content (css-multicol-1 §4): each one's centre line and its ends,
    // drawn with the container's column-rule.
    struct ColumnRule {
        float x = 0;
        float top = 0;
        float bottom = 0;
    };
    std::vector<ColumnRule> column_rules;

    // A box of a table's own making — a row, a row group, a column — has
    // no style of its own to paint by, only a background color under the
    // cells. Null paints nothing.
    std::optional<Color> background;
    // The style that gives it background pictures, when one does: they are
    // laid out over the whole row, group or column (CSS 2.1 §17.5.1).
    css::ComputedStyle const* background_style = nullptr;

    // How far a reader can move this box's content to reach what is out
    // of sight (css-overflow-3 §3): the scrollable overflow region beyond
    // the scrollport's end edges, on each axis. Zero on a box that does
    // not scroll and on one whose content fits inside it. The scrollport
    // is the padding box, and a box that scrolls holds its own content —
    // what is inside a scroll container is not the reach of the one
    // around it.
    float scroll_range_x = 0;
    float scroll_range_y = 0;
    // The least offsets, zero or below: a box whose content starts at its
    // right or bottom edge (right-to-left text, a reversed flex container)
    // is scrolled back from there (css-overflow-3 §2.2).
    float scroll_least_x = 0;
    float scroll_least_y = 0;
    // How far the content travels from one end to the other.
    float scroll_extent_x() const { return scroll_range_x - scroll_least_x; }
    float scroll_extent_y() const { return scroll_range_y - scroll_least_y; }

    // The baseline of the first line box in flow inside this box (absolute
    // page y), when it has one: a table cell aligns on its row by it.
    std::optional<float> first_baseline;

    // The baseline of the last line box in flow inside this box (absolute
    // page y), when it has one: an inline-block sits on its line by it
    // (CSS 2.1 §10.8.1). A flex container's is its first item's.
    std::optional<float> last_baseline;

    // The line box this box was placed on — an atomic inline, or the piece
    // of an inline box drawn behind a line's words — numbered as its runs
    // are (`TextRun::line`); 0 for a box no line made.
    std::uint32_t line = 0;

    // text-overflow: ellipsis (css-overflow-3 §7.1) on a block container
    // that clips along its lines: the edges of its content box, absolute,
    // which its lines are ended at, and the faces of its own font, which
    // the ellipsis is drawn in. Layout cuts nothing: the lines stay whole —
    // to be measured, selected, pointed at, scrolled into view — and the
    // painter hides what runs out past the end edge where the content now
    // stands. Unset on a box that ends no line so. `swapped` as a run's is:
    // the edges are the page's top and bottom ones, the lines running down
    // the page, or up it when `reversed`.
    struct Elision {
        float left = 0;
        float right = 0;
        bool swapped = false;
        bool reversed = false;
    };
    std::optional<Elision> elision;

    // The line boxes whose runs and boxes this fragment holds: where the
    // block's own text stands on the line (absolute page y), which is where
    // an ellipsis stands; how far floats beside the line hold its box in
    // from the block's content edges (kept only in a block that ends its
    // lines in an ellipsis); and the line box's top and bottom, where a
    // fragmentation context may break between lines. A block that ends its
    // lines so also keeps which way each one reads, and what stands at its
    // two ends when it runs out there.
    struct LineMarks {
        // The runs at the line-left end and at the line-right one, set out
        // from the mark's own left edge, and how wide each mark is.
        std::array<std::vector<TextRun>, 2> runs {};
        std::array<float, 2> room {};
    };
    struct LineBox {
        std::uint32_t number = 0;
        float baseline = 0;
        float left_inset = 0;
        float right_inset = 0;
        float top = 0;
        float bottom = 0;
        bool rtl = false;
        std::shared_ptr<LineMarks const> marks {};
    };
    std::vector<LineBox> lines;
    // The lines of a block laid out at right angles to the page, once it has
    // been turned onto it: only what the painter ends them by, `baseline`
    // being a place across the page.
    std::vector<LineBox> turned_lines;
};

struct Fragment : FragmentData {
    std::vector<Fragment> children;
    // What content-visibility: hidden skipped (css-contain-2 §4.1): laid
    // out for the scripts that measure it, as the shipping engines do on
    // demand, and never painted, hit or read out — nothing but the
    // measuring looks here.
    std::vector<Fragment> skipped;
};

struct LayoutResult {
    Fragment root; // the html element's fragment
    // How far down the viewport can be scrolled to: the bottom of the root's
    // box or of whatever reaches out of it, whichever is lower.
    float page_height = 0;
    // How far across it the viewport can be scrolled: from `least` (below
    // zero when the page starts at its right edge) to `range`. What the
    // root itself clips is not there to be scrolled to.
    float page_least_x = 0;
    float page_range_x = 0;
    // The overflow the viewport took from the root element or from body.
    // `hidden` and `clip` down the page mean the reader's wheel, keys and
    // bar do not move it; a script's scrollTo still does under `hidden`.
    css::Overflow viewport_overflow_x = css::Overflow::Visible;
    css::Overflow viewport_overflow_y = css::Overflow::Visible;
    Color canvas_background; // html/body background propagation
    // The root element had nothing of its own to give, so its body child's
    // background became the canvas's instead: the painter lays that box's
    // image layers over the whole canvas, positioned against the box
    // itself (css-backgrounds-3 §2.11.2).
    bool canvas_background_from_body = false;
    // Whether the canvas color came from the document at all — html's or
    // body's background color — rather than being the white a page starts
    // on: a frame whose document gives none is transparent.
    bool canvas_background_given = false;
    // The page is written in a vertical mode: its fragments were laid out
    // in the frame of that mode and turned into the page's axes at the end,
    // so a pass that reads the styles' physical offsets against them — the
    // sticky pass — is only right before the turn.
    bool vertical = false;
    // The viewport on the page, where its scroll has it: what a background
    // that is `fixed` is placed against.
    float viewport_x = 0;
    float viewport_y = 0;
    float viewport_width = 0;
    float viewport_height = 0;
    // Device px per CSS px the page was laid out at: what the painter draws
    // its own built-in shapes (a control's check mark, a caret) with.
    float device_scale = 1;
    // The styles of the anonymous boxes layout made (a table around loose
    // cells, an inline-table in a line): fragments point at them, so they
    // live as long as the result does.
    std::vector<std::shared_ptr<css::ComputedStyle const>> owned_styles;
    // Some boxes were laid out in a turned frame (a vertical writing mode
    // inside the page) and point at turned copies of their styles.
    bool turned_styles = false;
    // Boxes placed by how far things are scrolled: an anchored box that
    // follows a scroller and has other places to try, or hides when it
    // overflows (css-anchor-position-1 §4). Scrolling one of `scrollers`,
    // or the page where `page` says, may place them elsewhere: the page is
    // laid out again then.
    struct ScrollPlaced {
        std::vector<dom::Element const*> scrollers;
        bool page = false;
    };
    ScrollPlaced scroll_placed;
};

// A decoded picture and the density its source was chosen at: a 400-pixel
// picture picked for a 200 px slot has density 2, and its intrinsic size in
// CSS px is its pixel size over the density.
struct PageImage {
    std::shared_ptr<Bitmap const> bitmap;
    float density = 1;
    // Fetched from another origin than the page's: shown the way round its
    // Exif block says whatever image-orientation asks (css-images-3 §6.2),
    // so that a page cannot learn the block from the picture's shape.
    bool cross_origin = false;
    // A video's poster: a still picture, drawn as one (a frame of the video
    // is opaque and always smoothed).
    bool poster = false;
};

// Decoded images by element, supplied by whoever fetched them.
using ImageMap = std::unordered_map<dom::Element const*, PageImage>;

// What an object or an embed represents, as the realm of its document decided
// it (HTML §4.8.6, §4.8.7): a document in a window of its own, an image, an
// object's fallback content, or nothing.
enum class Embedded : std::uint8_t { Document, Image, Fallback, Nothing };
using EmbeddedStates = std::unordered_map<dom::Element const*, Embedded>;

// How far a box that scrolls has had its content moved, and by which
// element: the shell's live state, as the form controls' values are. A box
// not named here sits at its origin, which is where every box starts. The
// numbers are read back against the fragment's own `scroll_range_*`, so an
// offset left over from a page that has since changed shape can never move
// content further than there is content to reach.
using ScrollOffsets = std::unordered_map<dom::Element const*, ScrollOffset>;

// Which edges a box's content starts at: where it is scrolled from, and the
// side past which nothing can be scrolled to (css-overflow-3 §2.2).
struct ScrollOrigin {
    bool right = false;
    bool bottom = false;
};
ScrollOrigin scroll_origin_of(css::ComputedStyle const& style);

// What a fragment's content is actually moved by: the offset it was given,
// held inside what the box can reach.
ScrollOffset scroll_of(Fragment const& fragment, ScrollOffsets const* offsets);

// Whether a box holds a scrollport its content can be moved within.
bool is_scroll_container(Fragment const& fragment);

// How far inside its border box, side by side, a box's contents are cut on
// the axes that clip: the overflow clip edge (css-overflow-4 §3.2), which
// for a scroll container is never outside its padding box. Below zero, the
// edge is that far outside the border box.
struct ClipInsets {
    float top = 0;
    float right = 0;
    float bottom = 0;
    float left = 0;
};
ClipInsets clip_insets(Fragment const& fragment);

// Moves the content of every box named in `offsets` to the offset asked
// for, from wherever it currently stands — `applied` is what was last put
// on this tree and is brought up to date with it. Scrolling is applied to
// the fragments rather than at painting time so that everything reading
// the tree — the painter, hit-testing, the selection, find-in-page, the
// devtools overlay — sees the coordinates the content is actually drawn
// at, with no second convention to keep in step. A box left where it was
// is not touched, so a wheel notch moves one subtree and nothing else.
// The tree from a fresh layout has nothing applied to it: start `applied`
// empty each time it is laid out again.
void apply_scroll(Fragment& root, ScrollOffsets const& offsets, ScrollOffsets& applied);

// The page's own scroll, put on the fragments the way a box's is, and for
// the same reason: whoever reads the tree sees where the content is drawn.
// The painter moves the whole page up by the scroll; a fixed box is
// anchored to the viewport, so it is moved down the page by as much here
// and the two cancel where the viewport is. Then everything that sticks is
// stuck again — against the viewport where it now stands, `scroll` down
// the page and `viewport_width` by `viewport_height`, or against the
// scrollport of the box around it, whose content `apply_scroll` may just
// have moved — so this runs after that, on every change to either.
// `applied` is what was last put on this tree, brought up to date; a fresh
// layout carries nothing, so start it empty each time the page is laid
// out again. `box_scrolls` is what `apply_scroll` has put on the boxes
// that scroll — its `applied` — which is where their content now stands.
void apply_page_scroll(LayoutResult& page, float viewport_width, float viewport_height,
    ScrollOffset scroll, ScrollOffset& applied, ScrollOffsets const* box_scrolls);

// The pictures the stylesheets name as backgrounds, by the URL a style's
// background image carries (resolved, fragment dropped), decoded; the
// painter draws through this.
using BackgroundImages = std::unordered_map<std::string, std::shared_ptr<Bitmap const>>;

// `css_images` are the pictures the stylesheets name, as the painter is
// given them, for what layout sizes by a picture of a style's (a list
// item's marker); without them such a box lays out as if it had none.
// `controls` is the live state of the page's form controls (values typed,
// boxes checked, the focused one); without it the markup's defaults show.
// `viewport_height` sizes the initial containing block for absolutely and
// fixed positioned boxes; zero means the page's own height. Every length
// is in device px; `device_scale` is how many of them a CSS px is, for the
// few sizes layout owns itself (a control's edges, an embedded box with no
// size of its own) — the styles arrive already scaled.
// The boxes a page's layouts keep from one layout to the next, as Blink
// keeps a box's last layout result and Gecko its frames: a box that forms
// its own formatting context, laid out again with the same inputs and with
// nothing in it changed since, is the box laid out before. Owned by whoever
// lays the page out again (a tab, a script's oracle); `drop` the elements
// whose style a restyle changed in any way (css::RestyleOutcome::changed) —
// with them their ancestors — and `clear` when everything may have (a whole
// restyle, the counters walked again, new sheets or fonts, another scale).
class LayoutCache {
public:
    LayoutCache();
    ~LayoutCache();
    LayoutCache(LayoutCache&&) noexcept;
    LayoutCache& operator=(LayoutCache&&) noexcept;
    LayoutCache(LayoutCache const&) = delete;
    LayoutCache& operator=(LayoutCache const&) = delete;
    void clear();
    void drop(std::span<dom::Element const* const> elements);
    // How many boxes it holds now: what a test reads to see that the boxes
    // kept for elements that have left the page do not stay.
    std::size_t boxes() const;
    struct Impl;
    Impl& impl() { return *m_impl; }

private:
    std::unique_ptr<Impl> m_impl;
};

// Where things are scrolled to as the page is laid out: what an anchored
// box that follows a scroller is tried against (LayoutResult::scroll_placed).
// The tree made still stands at the start of everything.
struct LaidOutScrolls {
    ScrollOffsets const* boxes = nullptr;
    ScrollOffset page;
};

// Whether an element is in a box that is held to the viewport and moves with
// the page all the same, following an anchor in it: across, and down.
std::pair<bool, bool> follows_page(Fragment const& root, dom::Element const& element);

// The narrowest a document can be laid out without anything in it sticking
// out, and the width at which nothing in it has to wrap: the min-content and
// max-content contributions of its root element (css-sizing-3 §5.2), which
// do not depend on the viewport. Both 0 for a document with no root box, and
// for one written in a vertical mode.
struct ContentWidths {
    float min = 0;
    float max = 0;
};

// `widths`, when given, is filled in along the way.
LayoutResult layout_document(dom::Document const& document, css::StyleMap const& styles,
    float viewport_width, ImageMap const* images = nullptr,
    ControlStates const* controls = nullptr, float viewport_height = 0, float device_scale = 1,
    EmbeddedStates const* embedded = nullptr, BackgroundImages const* css_images = nullptr,
    LayoutCache* cache = nullptr, LaidOutScrolls const* scrolls = nullptr, ContentWidths* widths = nullptr);

// How much work the calling thread's last layout_document was: the boxes it
// laid out, of the kind a layout can keep (those of their own formatting
// context, and blocks in a flow with no float beside them), and how many it
// took as an earlier layout — or itself, earlier — had laid them out. What a
// change costs is read from these: a layout after a small change lays out
// the boxes around the change and takes the rest.
struct LayoutCounts {
    std::uint64_t laid_out = 0;
    std::uint64_t taken = 0;
};
LayoutCounts last_layout_counts();

// The proof that what a layout keeps is what it would have made. With
// SASHFOLD_CHECK_LAYOUT=1 in the environment, or after check_layouts(true)
// on the calling thread (false turns it off again whatever the environment
// says), every layout_document that took a box laid out before lays the
// page out once more with nothing kept and compares the two; the first
// place they differ is told on stderr as "layout check: ...". The second
// layout starts from what the first started from and leaves nothing of its
// own with the document. layout_check_counts tells how many of the calling
// thread's layouts were compared so, and how many differed: what a test
// holds a page to.
struct LayoutCheckCounts {
    std::uint64_t compared = 0;
    std::uint64_t differed = 0;
};
void check_layouts(bool on);
LayoutCheckCounts layout_check_counts();

// The content boxes of the size query containers (css-conditional-5 §6.1)
// a layout made, by element: what a StyleSet answers container queries
// and cq lengths against. A caller whose set reads_containers() hands
// these to set_container_sizes and, when they changed, restyles and lays
// out again, until they settle — a container's box never depends on what
// its queries change inside it, so each round settles at least one more
// level of nested containers.
css::ContainerSizes container_sizes(LayoutResult const& page);

// The loop above: while the set's styles read a query container and the
// containers' boxes in `page` are not the ones the set answered against,
// hands the set the new boxes and calls `again`, which brings the styles
// up to date with them and lays `page` out anew. Bounded, so that a page
// whose answers never settle (a query on a box its own answer resizes
// through a sibling) still ends.
void settle_containers(css::StyleSet& set, LayoutResult const& page, std::function<void()> const& again);

// Where a laid-out page shows the pictures that move (an animated GIF,
// PNG or WebP), for a host that plays them: only one in view takes its next frame.
// `bitmaps` are the frames those pictures show now, `addresses` the ones a
// style names by url(), and the view is the page rows from `view_top` to
// `view_bottom`. A box that the rows cannot be told for — fixed, stuck,
// transformed, or inside a box that scrolls or one of those — counts as in
// view.
struct PictureUses {
    // The bitmaps a box in view shows as its own picture.
    std::unordered_set<Bitmap const*> shown;
    // The addresses a box in view paints by its style; and for every
    // address a box paints by its style, in view or not, the elements whose
    // boxes do: all of them show the frame one of them is seen to take.
    std::unordered_set<std::string> named_in_view;
    std::unordered_map<std::string, std::vector<dom::Element const*>> named;
    // Those of them the canvas takes from the root or the body: painted
    // over the whole page, not over one box.
    std::unordered_set<std::string> on_canvas;
    // The bitmaps and the addresses that some box shows in a way a host
    // cannot show apart from the page's painting (as a layer of its own,
    // put where the painting left open): under a filter, a mask or a clip
    // path, in a box an animation runs on, fixed or stuck or inside a box
    // that scrolls, with each pixel kept a block (image-rendering), fixed
    // to the viewport as a background, on the canvas, as anything but an
    // <img> or a background layer, or where another box blends with what is
    // under it or filters it.
    std::unordered_set<Bitmap const*> not_apart;
    std::unordered_set<std::string> named_not_apart;
    // Those that some box shows as more than one rectangle laid straight on
    // the page: under a transform or an opacity, or tiled.
    std::unordered_set<Bitmap const*> laid;
    std::unordered_set<std::string> named_laid;
    // The largest area, in square pixels, a box in view shows each of them
    // over.
    std::unordered_map<Bitmap const*, float> area;
    std::unordered_map<std::string, float> named_area;
};
PictureUses picture_uses(LayoutResult const& page, std::unordered_set<Bitmap const*> const& bitmaps,
    std::unordered_set<std::string> const& addresses, float view_top, float view_bottom);

// Every box of the page that shows one of the bitmaps `next` is keyed by
// shows the bitmap it names instead: a moving picture's next frame, of the
// same size, with nothing laid out again. How many boxes took one.
std::size_t swap_pictures(LayoutResult& page,
    std::unordered_map<Bitmap const*, std::shared_ptr<Bitmap const>> const& next);

// Brings a laid-out page up to date with styles whose changes are paint's
// alone (css::RestyleOutcome::layout false): the boxes of `repainted`
// already read their updated styles, so what is left is what layout made
// from a style — a box's transform when it turns or scales the box, and
// the picture of an <svg> whose content changed, drawn again at its size.
// False, having changed nothing that matters, when the boxes cannot take
// the change where they stand (a transform that moves the box, or that
// came or went; a page in a vertical mode): the caller lays out again.
// With no `images` (a caller that measures and never paints) no picture is
// drawn again.
bool restyle_in_place(LayoutResult& page, std::span<dom::Element const* const> repainted, css::StyleMap const& styles,
    ImageMap const* images);


// Faults in a finished fragment tree that no reference picture can show:
// a box placed twice at the same coordinates draws the same ink twice, a
// coordinate that is not a number paints nothing anywhere, and a size
// below zero is a subtraction that went the wrong way. Only faults that
// are wrong on any page belong here: one that fires on correct layout is
// noise, and noise is how an instrument comes to be ignored. Each is returned as
// one line naming the element and what is wrong with it; an empty answer
// is a tree with none of them. Cheap enough to run on every page a test
// renders, which is where it earns its keep — the picture cannot tell.
std::vector<std::string> check_fragments(LayoutResult const& result);

// The text of one node as `text-transform` has it measured and drawn.
std::u32string transformed_text(std::u32string_view text, css::TextTransform transform);

// Moves a fragment and everything it holds by (dx, dy).
void shift_fragment(Fragment& fragment, float dx, float dy);
// Where the button at a field's end is (ControlBox::side): inside its frame,
// at the end its text runs towards.
FragmentData::ControlBox::Span side_button_box(FragmentData::ControlBox const& control, bool rtl, float scale);

}
