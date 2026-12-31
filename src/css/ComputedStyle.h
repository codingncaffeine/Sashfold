#pragma once

// Computed style for the first property set: enough to lay out and paint the
// reader web's block/inline content. Lengths that layout must resolve against
// a containing block stay as LengthPercent; everything else is resolved here.

#include "css/CounterStyles.h"
#include "css/LengthMath.h"
#include "css/LengthPercent.h"
#include "css/OverflowStyle.h"
#include "css/TextDecorStyle.h"
#include "css/ScrollStyle.h"
#include "core/Bitmap.h"
#include "text/AxisSetting.h"
#include "css/Transform.h"

#include <algorithm>
#include <cstddef>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sashfold::css {

struct ComponentValue;
struct AnimationLists;
struct TransitionLists;
struct ShapeOutside;
struct AnchorStyle;
struct TimelineStyle;

// One custom property (--name) as an element settled it: the component
// values it was written as, with any var() inside them already substituted.
// Immutable once made, and shared by pointer between every set that holds
// it, so a descendant inherits the object and never a copy of its tokens.
// An entry that is not valid holds the guaranteed-invalid value: `initial`,
// a cycle or a reference with nothing to stand for it, which hides the
// value of the same name the element would otherwise inherit.
struct CustomProperty {
    std::string name;
    std::vector<ComponentValue> value;
    bool valid = true;
};

// The custom properties in force on an element: the entries that differ
// from a base set, over that base, both sorted by name. The base is flat (no
// base of its own, no invalid entries) and shared with the ancestor that
// made it, so an element declaring a few properties under a root declaring
// hundreds copies only the few that differ, and those as pointers.
class CustomProperties {
public:
    using Entry = std::shared_ptr<CustomProperty const>;

    // The value `name` stands for, or null when it has none: never set, or
    // set to the guaranteed-invalid value.
    std::vector<ComponentValue> const* find(std::string_view name) const;

    std::shared_ptr<CustomProperties const> base;
    std::vector<Entry> entries;
};

// How a list marker, and a counter() in the content property, writes a
// number. The glyph kinds ignore the number; the alphabetic and additive
// ones fall back to decimal outside the range they can spell.
// Where a list item's marker sits (CSS 2.1 §12.5.1): outside the principal
// box, hanging in the margin, or inside it as the first thing on the item's
// first line, which is what a list with its padding zeroed needs if the
// marker is to be seen at all.
enum class ListStylePosition : std::uint8_t {
    Outside,
    Inside,
};

// One piece of the content property's value.
struct ContentItem {
    enum class Kind : std::uint8_t {
        String, // the text itself
        Attr, // the originating element's attribute named by text
        OpenQuote,
        CloseQuote,
        NoOpenQuote, // the depth changes, nothing is inserted
        NoCloseQuote,
        Counter, // counter(name, style): the innermost instance in scope
        Counters, // counters(name, separator, style): every instance, outermost first
    };
    Kind kind = Kind::String;
    std::string text; // String: the text; Attr, Counter, Counters: the name
    std::string fallback; // Attr: what stands in when the attribute is absent;
                          // Counters: what goes between the values
    ListStyleType style = ListStyleType::decimal(); // Counter, Counters: how a value is written
};

// One counter operation: the counter's name and the integer beside it.
// A counter's value: wide enough for the longhand East Asian styles, which
// write numbers to sixteen digits (css-counter-styles-3 §7.1).
using CounterValue = long long;
constexpr CounterValue counter_value_max = 9007199254740991; // what a CSS number holds exactly
constexpr CounterValue counter_value_min = -9007199254740991;

struct CounterOp {
    std::string name;
    CounterValue value = 0;

    bool operator==(CounterOp const&) const = default;
};

// What counter-reset, counter-increment and counter-set name, in the order
// they were written. An empty list is `none`.
using CounterOps = std::vector<CounterOp>;

// One shadow of box-shadow (css-backgrounds-3 §7.1) or text-shadow
// (css-text-decor-4 §7): its offset, blur radius and spread distance in px
// (a text shadow has no spread and is never inset), and its color —
// currentcolor kept as such, so that an inherited text shadow takes the
// color of the element it falls on.
struct Shadow {
    float x = 0;
    float y = 0;
    float blur = 0;
    float spread = 0;
    Color color;
    bool current_color = true;
    bool inset = false;

    bool operator==(Shadow const&) const = default;
};

// A shadow list, in the order written: the first is drawn on top. An empty
// list (or none at all) is `none`.
using Shadows = std::vector<Shadow>;

// One function of a filter list (filter-effects-1 §11): what `filter` and
// `backdrop-filter` are made of, applied in the order written.
struct FilterFunction {
    enum class Kind : std::uint8_t { Blur, Brightness, Contrast, DropShadow, Grayscale, HueRotate, Invert, Opacity, Saturate, Sepia, Reference };
    Kind kind = Kind::Blur;
    // Blur: the standard deviation in px. Hue-rotate: degrees. The others
    // but drop-shadow: the amount as a number, 1 for 100%.
    float amount = 0;
    // Drop-shadow: its offset and color; its blur is `amount`.
    float x = 0;
    float y = 0;
    Color color;
    bool current_color = true;
    // Reference: the URL of an SVG <filter> as written.
    std::string reference;

    bool operator==(FilterFunction const&) const = default;
};
using FilterList = std::vector<FilterFunction>;

// The content property: normal (a ::before or ::after generates no box),
// none (the same), or the items a generated box shows.
struct Content {
    enum class Kind : std::uint8_t {
        Normal,
        None,
        Items,
    };
    Kind kind = Kind::Normal;
    std::vector<ContentItem> items;
    // The alternative text after a slash (css-content-3 §1.2), which the
    // accessibility tree takes in place of what is drawn: strings,
    // attr() and counters; nothing when the value has no slash.
    std::optional<std::vector<ContentItem>> alt;
};

// The pairs of quotation marks the quotes property names, outermost first;
// null is auto (the language's marks), an empty list is none.
using QuotePairs = std::vector<std::pair<std::string, std::string>>;

struct GeneratedContent;


// clip-path (css-masking-1 §5.1): a basic shape, sized against one of the
// element's boxes, outside of which nothing of the element is painted or
// answers the pointer.
struct ClipPath {
    enum class Shape : std::uint8_t { Box, Inset, Circle, Ellipse, Polygon, Path, Commands };
    enum class Box : std::uint8_t { Border, Padding, Content, Margin };
    // One command of shape() (css-shapes-2 §3.2): where the pen goes, `by`
    // from where it is and else from the reference box's corner.
    struct Command {
        enum class Verb : std::uint8_t { Move, Line, HLine, VLine, Curve, Smooth, Arc, Close };
        // What a control point is measured from: the command's own way
        // (the pen for `by`, the box for `to`), or as `from` says.
        enum class From : std::uint8_t { Usual, Start, End, Origin };
        Verb verb = Verb::Line;
        bool by = false;
        LengthPercent x = LengthPercent::px(0);
        LengthPercent y = LengthPercent::px(0);
        std::uint8_t controls = 0; // Curve: 1 or 2; Smooth: 0 or 1
        LengthPercent control_x[2] = { LengthPercent::px(0), LengthPercent::px(0) };
        LengthPercent control_y[2] = { LengthPercent::px(0), LengthPercent::px(0) };
        From control_from[2] = { From::Usual, From::Usual };
        // Arc: one radius or two, which way round, the longer way, and its turn in degrees.
        LengthPercent radius_x = LengthPercent::px(0);
        LengthPercent radius_y = LengthPercent::px(0);
        bool two_radii = false;
        bool clockwise = false;
        bool large = false;
        float rotate = 0;
        bool operator==(Command const&) const = default;
    };
    // A circle's or an ellipse's radius: a length or percentage, or as far
    // as the nearest or the farthest side of the reference box.
    struct Radius {
        enum class Kind : std::uint8_t { Length, ClosestSide, FarthestSide };
        Kind kind = Kind::ClosestSide;
        LengthPercent length = LengthPercent::px(0);
    };
    Shape shape = Shape::Box;
    Box box = Box::Border;
    // Inset: the four offsets (top, right, bottom, left) and the corner
    // radii, horizontal then vertical, from the top left clockwise.
    LengthPercent inset[4] = { LengthPercent::px(0), LengthPercent::px(0), LengthPercent::px(0), LengthPercent::px(0) };
    LengthPercent radii[8] = { LengthPercent::px(0), LengthPercent::px(0), LengthPercent::px(0), LengthPercent::px(0),
        LengthPercent::px(0), LengthPercent::px(0), LengthPercent::px(0), LengthPercent::px(0) };
    // Circle and ellipse: the radii and the center.
    Radius radius_x;
    Radius radius_y;
    LengthPercent center_x = LengthPercent::percent_of(50);
    LengthPercent center_y = LengthPercent::percent_of(50);
    bool center_given = false; // written, and so said back
    // Polygon: its corners. Path: SVG path data, in px from the box's
    // corner. Both: the rule that says what is inside.
    std::vector<std::pair<LengthPercent, LengthPercent>> points;
    std::string path;
    // Device px per CSS px where the path was written: its numbers are CSS px.
    float path_scale = 1;
    bool even_odd = false;
    // Commands: where shape() starts, and what it draws from there.
    LengthPercent from_x = LengthPercent::px(0);
    LengthPercent from_y = LengthPercent::px(0);
    std::vector<Command> commands;
};

enum class Display : std::uint8_t {
    Block,
    Inline,
    ListItem,
    FlowRoot, // a block whose contents form their own formatting context
    Flex, // a block-level flex container
    Grid, // a block-level grid container
    // The inline-level counterparts: one atomic box on its line, laid out
    // inside as the block-level kind is, sized to its contents, its
    // baseline the line's.
    InlineBlock,
    InlineFlex,
    InlineGrid,
    // Tables (CSS 2.1 §17): the table box (block-level, or inline-level as
    // inline-table) and the table-internal boxes; a table-internal box
    // outside a table gets an anonymous table around it, and a column or
    // column group renders nothing of its own but a background.
    Table,
    InlineTable,
    TableRowGroup,
    TableHeaderGroup,
    TableFooterGroup,
    TableRow,
    TableCell,
    TableCaption,
    TableColumnGroup,
    TableColumn,
    // CSS Display 3 §2.5: the element generates no box of its own; its
    // ::before, children and ::after generate theirs in its place, as if
    // they were its parent's. Its style is still what they inherit.
    Contents,
    None,
};

// Whether a display is table-internal: a proper child of a table, or a
// cell, which lives in a row.
constexpr bool is_table_internal(Display display)
{
    switch (display) {
    case Display::TableRowGroup:
    case Display::TableHeaderGroup:
    case Display::TableFooterGroup:
    case Display::TableRow:
    case Display::TableCell:
    case Display::TableCaption:
    case Display::TableColumnGroup:
    case Display::TableColumn:
        return true;
    default:
        return false;
    }
}

constexpr bool is_table_display(Display display)
{
    return display == Display::Table || display == Display::InlineTable;
}

// Whether a display makes a block-level box: one that takes lines of its own
// among its siblings rather than sitting on one of theirs.
constexpr bool is_block_level_display(Display display)
{
    return display == Display::Block || display == Display::ListItem
        || display == Display::FlowRoot || display == Display::Flex || display == Display::Grid
        || display == Display::Table;
}

// Whether a display makes a block container: a box that holds either lines
// of text or block-level boxes of its own. A flex or grid container holds
// items instead, and a table box holds rows, so neither has a first line —
// which is why ::first-line and ::first-letter pass them by.
constexpr bool is_block_container_display(Display display)
{
    return display == Display::Block || display == Display::ListItem
        || display == Display::FlowRoot || display == Display::InlineBlock
        || display == Display::TableCell || display == Display::TableCaption;
}

// What an SVG shape is filled or stroked with (SVG 2 §13.2): nothing, a
// color, the element's own `color`, or a paint server named by its id — a
// gradient in its <defs>. A reference keeps a fallback color for when the
// id names nothing.
struct SvgPaint {
    enum class Kind : std::uint8_t { None, Color, CurrentColor, Reference };
    Kind kind = Kind::Color;
    Color color = Color::rgb(0, 0, 0);
    std::string reference; // the id, without its #
    bool has_fallback = false; // a color after the url(): what to use when the id resolves to nothing

    static SvgPaint none() { return SvgPaint { Kind::None, {}, {}, false }; }
};

enum class FillRule : std::uint8_t { NonZero, EvenOdd };
enum class StrokeLineCap : std::uint8_t { Butt, Round, Square };
enum class StrokeLineJoin : std::uint8_t { Miter, Round, Bevel };
// color-interpolation and color-interpolation-filters (SVG 2 §13.10.1,
// filter-effects-1 §11.1): the color space colors are mixed in.
enum class SvgColorSpace : std::uint8_t { Auto, Srgb, LinearRgb };
enum class ShapeRendering : std::uint8_t { Auto, OptimizeSpeed, CrispEdges, GeometricPrecision };
enum class TextRendering : std::uint8_t { Auto, OptimizeSpeed, OptimizeLegibility, GeometricPrecision };
enum class TextAnchor : std::uint8_t { Start, Middle, End };
enum class VectorEffect : std::uint8_t { None, NonScalingStroke, NonScalingSize, NonRotation, FixedPosition };
// paint-order (SVG 2 §13.9), as its shortest spelling: the parts named are
// painted first, in that order, and the rest after them in the usual one
// (fill, stroke, markers). `fill` paints as `normal` does and is said back
// as written.
enum class PaintOrder : std::uint8_t { Normal, Fill, FillMarkers, Stroke, StrokeMarkers, Markers, MarkersStroke };

// The SVG properties that are not inherited and that few elements write:
// the geometry properties (SVG 2 §7.1: a circle's center and radius, a
// rectangle's corner and corner radii), a path's data, the two filter
// colors, and vector-effect. A style holds none of this while every one is
// at its initial value.
struct SvgGeometry {
    LengthPercent cx = LengthPercent::px(0);
    LengthPercent cy = LengthPercent::px(0);
    LengthPercent r = LengthPercent::px(0);
    LengthPercent rx = LengthPercent::auto_value();
    LengthPercent ry = LengthPercent::auto_value();
    LengthPercent x = LengthPercent::px(0);
    LengthPercent y = LengthPercent::px(0);
    // d: the path data in its canonical spelling ("M 0 0 L 1 1"); null: none.
    std::shared_ptr<std::string const> d;
    Color flood_color = Color::rgb(0, 0, 0);
    bool flood_color_current = false;
    float flood_opacity = 1;
    Color lighting_color = Color::rgb(255, 255, 255);
    bool lighting_color_current = false;
    VectorEffect vector_effect = VectorEffect::None;

    bool operator==(SvgGeometry const& other) const
    {
        return cx == other.cx && cy == other.cy && r == other.r && rx == other.rx && ry == other.ry && x == other.x && y == other.y
            && (d == other.d || (d && other.d && *d == *other.d)) && flood_color == other.flood_color
            && flood_color_current == other.flood_color_current && flood_opacity == other.flood_opacity
            && lighting_color == other.lighting_color && lighting_color_current == other.lighting_color_current
            && vector_effect == other.vector_effect;
    }
};

// The marker a vertex is drawn with (SVG 2 §13.8.4): the URL as written,
// null for none.
using MarkerReference = std::shared_ptr<std::string const>;

enum class BorderCollapse : std::uint8_t {
    Separate,
    Collapse,
};

enum class CaptionSide : std::uint8_t {
    Top,
    Bottom,
};

enum class EmptyCells : std::uint8_t {
    Show,
    Hide,
};

enum class TableLayout : std::uint8_t {
    Auto,
    Fixed,
};

enum class FlexDirection : std::uint8_t {
    Row,
    RowReverse,
    Column,
    ColumnReverse,
};

enum class FlexWrap : std::uint8_t {
    NoWrap,
    Wrap,
    WrapReverse,
};

// How a line's free main-axis space is shared out — and, for a grid, how
// the columns share the container's free width. Normal is the initial
// value: flex-start on a flex line, stretch (the auto tracks grow) in a grid.
enum class JustifyContent : std::uint8_t {
    Normal,
    FlexStart,
    FlexEnd,
    Center,
    SpaceBetween,
    SpaceAround,
    SpaceEvenly,
    Stretch,
};

// How items sit across their line, or in their grid area's axis; Auto
// (align-self and justify-self only) defers to the container's align-items
// or justify-items. Normal is the initial value: stretch, except that a
// replaced grid item keeps its own size (start).
enum class AlignItems : std::uint8_t {
    Auto,
    Normal,
    Stretch,
    FlexStart,
    FlexEnd,
    Center,
    Baseline,
};

// How a multi-line container's lines share its free cross-axis space.
enum class AlignContent : std::uint8_t {
    Stretch,
    FlexStart,
    FlexEnd,
    Center,
    SpaceBetween,
    SpaceAround,
    SpaceEvenly,
};

// The alignment keyword as written. Each alignment property computes to the
// keyword specified (css-align-3), while the enums above fold the synonyms
// layout treats alike — start, left and self-start into flex-start, normal
// into stretch for align-content — so the keyword itself is kept beside them
// for a script that reads the value back. The enumerators run in the order
// of alignment_keywords, which spells them.
enum class AlignmentKeyword : std::uint8_t {
    Normal,
    Auto,
    Stretch,
    Start,
    End,
    FlexStart,
    FlexEnd,
    SelfStart,
    SelfEnd,
    Left,
    Right,
    Center,
    Baseline,
    SpaceBetween,
    SpaceAround,
    SpaceEvenly,
    AnchorCenter, // a positioned box centred on its anchor (css-anchor-position-1 §5.1)
    Legacy, // justify-items: legacy with no direction, until it is settled against the parent's value
};
inline constexpr char const* alignment_keywords[] = { "normal", "auto", "stretch", "start", "end", "flex-start",
    "flex-end", "self-start", "self-end", "left", "right", "center", "baseline", "space-between", "space-around",
    "space-evenly", "anchor-center", "legacy" };
static_assert(std::size(alignment_keywords) == static_cast<std::size_t>(AlignmentKeyword::Legacy) + 1);

// One alignment property's value (css-align-3 §4): its keyword and the
// words that may stand with it. `safe` and `unsafe` say what happens when
// the subject overflows (§4.4), `last` picks the last baseline (§4.2), and
// `legacy` (justify-items alone, §6.3) hands the value on to the children.
struct AlignmentWord {
    AlignmentKeyword keyword = AlignmentKeyword::Normal;
    bool safe = false;
    bool unsafe = false;
    bool last = false;
    bool legacy = false;
    bool operator==(AlignmentWord const&) const = default;
};

enum class Float : std::uint8_t {
    None,
    Left,
    Right,
};

enum class Position : std::uint8_t {
    Static,
    Relative, // laid out in flow, then shifted by its offsets
    Absolute, // out of flow, placed in the nearest positioned ancestor's padding box
    Fixed, // out of flow, placed in the viewport
    Sticky, // in flow; treated as relative until scroll containers land
};

enum class Clear : std::uint8_t {
    None,
    Left,
    Right,
    Both,
};

// Which box a written width or height names. Layout sizes content boxes, so
// under border-box the padding and the borders come off the written value.
enum class BoxSizing : std::uint8_t {
    ContentBox,
    BorderBox,
};

// appearance (css-ui-4 §6.2): whether a control is drawn with the platform's
// own look. `none` is the initial value; the built-in sheet gives a button
// `auto`, and every value but `none` is that look. The computed value is the
// keyword as written, so each compat keyword is kept apart; the enumerators
// run in the order of appearance_keywords, which spells them. The compat
// keywords are the specification's <compat-special> and <compat-auto>; the
// older push-button, slider-horizontal and square-button are no longer among
// them and are not parsed.
enum class Appearance : std::uint8_t {
    None,
    Auto,
    MenulistButton,
    Textfield,
    Searchfield,
    Textarea,
    Checkbox,
    Radio,
    Menulist,
    Listbox,
    Meter,
    ProgressBar,
    Button,
};
inline constexpr char const* appearance_keywords[] = { "none", "auto", "menulist-button", "textfield",
    "searchfield", "textarea", "checkbox", "radio", "menulist", "listbox", "meter", "progress-bar", "button" };
static_assert(std::size(appearance_keywords) == static_cast<std::size_t>(Appearance::Button) + 1);

// aspect-ratio (css-sizing-4 §5): the box's preferred ratio, its width over
// its height — none while `ratio` is zero. With `auto` written as well (or
// alone, the initial value) a replaced element that has a ratio of its own
// keeps its own; the number is then for one that has none yet.
struct AspectRatio {
    bool with_auto = true;
    float ratio = 0;
    bool operator==(AspectRatio const&) const = default;
};

// object-fit (css-images-3 §5.5): how a replaced element's picture is laid
// into its content box when the two are not the same shape.
enum class ObjectFit : std::uint8_t {
    Fill, // stretched to the box, the initial value
    Contain, // whole inside it, its ratio kept
    Cover, // covering it, its ratio kept, the rest cut off
    None, // at its own size
    ScaleDown, // the smaller of none and contain
    CoverScaleDown, // covering it, but never made larger than it is (css-images-4 §4.1)
};

// image-rendering (css-images-3 §6.1): how a picture is scaled. The first
// three ask for a smooth picture; crisp-edges and pixelated keep each of
// its pixels a block of one color when it is made larger.
enum class ImageRendering : std::uint8_t { Auto, Smooth, HighQuality, CrispEdges, Pixelated };

// object-view-box (css-images-5 §2): the part of a replaced element's
// picture that is its content, as an SVG viewBox is of a drawing: the
// rectangle is the picture's own size from then on, fitted and placed by
// object-fit and object-position. Written as one of the three rectangle
// functions and kept as written: inset() holds top, right, bottom, left
// from each edge; rect() the same four edges from the top and the left
// (`automatic` where one is auto: the picture's own edge); xywh() a corner
// and a size.
struct ObjectViewBox {
    enum class Kind : std::uint8_t { Inset, Rect, Xywh };
    Kind kind = Kind::Inset;
    LengthPercent values[4] = { LengthPercent::px(0), LengthPercent::px(0), LengthPercent::px(0), LengthPercent::px(0) };
    bool automatic[4] = { false, false, false, false };
    bool operator==(ObjectViewBox const&) const = default;
};

enum class Overflow : std::uint8_t {
    Visible,
    // clip: the box clips what it paints to its padding box and nothing
    // scrolls. It is kept apart from the rest because it alone lets the
    // other axis stay visible — and a box that clips only one axis does
    // not round what it holds along its corners.
    Clip,
    // hidden, auto and scroll all make the box a scroll container: it
    // contains its floats, keeps clear of others, clips what it paints to
    // its padding box, and holds a scrollport its content can be moved
    // within. They differ only in how a reader reaches what is out of
    // sight — `hidden` gives no way at all, `auto` a scrollbar once there
    // is something to reach, `scroll` a scrollbar whether or not there is.
    Hidden,
    Auto,
    Scroll,
};

// Whether a box with this value clips its content and scrolls within it:
// everything but `visible` and `clip`.
constexpr bool scrolls(Overflow overflow)
{
    return overflow == Overflow::Hidden || overflow == Overflow::Auto
        || overflow == Overflow::Scroll;
}

// Whether the axis shows a scrollbar: `scroll` always, `auto` only when
// there is something out of sight to reach.
constexpr bool shows_scrollbar(Overflow overflow, bool overflowing)
{
    return overflow == Overflow::Scroll || (overflow == Overflow::Auto && overflowing);
}

enum class Visibility : std::uint8_t {
    Visible,
    Hidden, // the box keeps its room and paints nothing (collapse counts as hidden)
};

// cursor (CSS UI 4 §8.1.1): the keywords, in the specification's order.
// `cursor_keywords` names them in the same order.
enum class Cursor : std::uint8_t {
    Auto,
    Default,
    None,
    ContextMenu,
    Help,
    Pointer,
    Progress,
    Wait,
    Cell,
    Crosshair,
    Text,
    VerticalText,
    Alias,
    Copy,
    Move,
    NoDrop,
    NotAllowed,
    Grab,
    Grabbing,
    EResize,
    NResize,
    NeResize,
    NwResize,
    SResize,
    SeResize,
    SwResize,
    WResize,
    EwResize,
    NsResize,
    NeswResize,
    NwseResize,
    ColResize,
    RowResize,
    AllScroll,
    ZoomIn,
    ZoomOut,
};
inline constexpr std::string_view cursor_keywords[] = {
    "auto", "default", "none", "context-menu", "help", "pointer", "progress", "wait", "cell", "crosshair", "text",
    "vertical-text", "alias", "copy", "move", "no-drop", "not-allowed", "grab", "grabbing", "e-resize", "n-resize",
    "ne-resize", "nw-resize", "s-resize", "se-resize", "sw-resize", "w-resize", "ew-resize", "ns-resize", "nesw-resize",
    "nwse-resize", "col-resize", "row-resize", "all-scroll", "zoom-in", "zoom-out",
};

// font-style: an oblique asks for the same slanted faces an italic does,
// and is told apart only where font-synthesis-style: oblique-only cares.
enum class FontStyle : std::uint8_t {
    Normal,
    Italic,
    Oblique,
};

// font-synthesis-style (css-fonts-4 §7.14): whether a slant the family has
// no face for may be faked — for italic and oblique alike, never, or for
// oblique alone.
enum class FontSynthesisStyle : std::uint8_t {
    Auto,
    None,
    ObliqueOnly,
};

// The inline base direction of a box's content (css-writing-modes-4 §2.1):
// which end of the line its content starts at, and what `start` and `end`
// mean everywhere they are written.
enum class Direction : std::uint8_t {
    Ltr,
    Rtl,
};

// Which way a box stacks its lines, and so which physical axis its inline
// axis runs along (css-writing-modes-4 §3.1). In a horizontal mode lines
// stack downwards and the text runs across; in a vertical one lines stack
// sideways and the text runs down the page.
enum class WritingMode : std::uint8_t {
    HorizontalTb,
    VerticalRl,
    VerticalLr,
    SidewaysRl,
    SidewaysLr,
};

constexpr bool is_vertical(WritingMode mode)
{
    return mode != WritingMode::HorizontalTb;
}

// Whether the lines stack towards the left — the block axis starting at
// the right edge, which is what `vertical-rl` means.
constexpr bool blocks_run_left(WritingMode mode)
{
    return mode == WritingMode::VerticalRl || mode == WritingMode::SidewaysRl;
}

// `sideways-lr` is the one mode whose inline axis runs upwards: its text
// reads from the bottom, so its start edge is the bottom, not the top.
constexpr bool inline_runs_up(WritingMode mode)
{
    return mode == WritingMode::SidewaysLr;
}

// How the glyphs of a horizontal script sit on a vertical line
// (css-writing-modes-4 §5.1). `mixed` turns them a quarter turn clockwise
// and leaves upright scripts standing; `upright` stands them all up.
enum class TextOrientation : std::uint8_t {
    Mixed,
    Upright,
    Sideways,
};

// How a box takes part in the bidirectional algorithm (css-writing-modes-4
// §2.2). Nothing reorders anything here yet, so the only value that changes
// what is drawn is `plaintext`, which gives each paragraph the direction its
// own first strongly directional character carries instead of the block's.
enum class UnicodeBidi : std::uint8_t {
    Normal,
    Embed,
    Isolate,
    BidiOverride,
    IsolateOverride,
    Plaintext,
};

// `Start` and `End` keep their names all the way to layout, where the
// block's own direction turns them into a side; `MatchParent` is settled
// against the parent while the style is computed and never reaches layout.
enum class TextAlign : std::uint8_t {
    Start,
    End,
    Left,
    Right,
    Center,
    Justify,
    MatchParent,
};

// How the last line of a block, and any line right before a forced break,
// is aligned (css-text-3 §7.2). `Auto` takes the block's own text-align,
// except that justified text starts its last line at the start edge —
// which is what `justify-all` exists to say otherwise about. `start` and
// `end` are settled against the block's direction at layout, `match-parent`
// against the parent's while the style is computed.
enum class TextAlignLast : std::uint8_t {
    Auto,
    Start,
    End,
    Left,
    Right,
    Center,
    Justify,
    MatchParent,
};

// What a justified line is allowed to stretch (css-text-3 §7.3). `none`
// turns justification off altogether; the rest are read, but the only
// method written is the one between words, so `inter-character` — and
// `distribute`, its old name — stretch the spaces like the others.
enum class TextJustify : std::uint8_t {
    Auto,
    None,
    InterWord,
    InterCharacter,
};

// text-box-edge and line-fit-edge (css-inline-3 §5.2, §5.3): the metrics of
// its font a box's first and last lines are trimmed to, over and under.
// `automatic` is text-box-edge's `auto` (what line-fit-edge says) and
// line-fit-edge's `leading` (the line-height's own edges; for trimming,
// the text edges).
enum class TextEdgeOver : std::uint8_t { Text, Cap, Ex, Ideographic, IdeographicInk };
enum class TextEdgeUnder : std::uint8_t { Text, Alphabetic, Ideographic, IdeographicInk };
struct TextEdge {
    bool automatic = true;
    TextEdgeOver over = TextEdgeOver::Text;
    TextEdgeUnder under = TextEdgeUnder::Text;
    bool operator==(TextEdge const&) const = default;
};

// text-wrap-style (css-text-4 §6.4). `pretty` and `stable` say how much care
// to take and leave the how to the engine; lines break here as under auto.
enum class TextWrapStyle : std::uint8_t {
    Auto,
    Balance, // lines as near one length as they go, in as few lines as ever
    Pretty,
    Stable,
};

enum class WhiteSpace : std::uint8_t {
    Normal,
    Pre,
    NoWrap,
    PreWrap,
    PreLine,
    BreakSpaces, // pre-wrap whose spaces take room at a line's end instead of hanging past it
};

// word-break (css-text-3 §5.2, css-text-4 for manual and auto-phrase).
// break-word is normal with the breaking of overflow-wrap: anywhere;
// auto-phrase breaks as normal does — the fallback the spec names for an
// engine without a phrase dictionary — and suppresses hyphenation; manual
// turns off the finding of word boundaries in the scripts that write no
// spaces (Thai and its neighbours), which here means no line ends inside
// their runs.
enum class WordBreak : std::uint8_t {
    Normal,
    BreakAll,
    KeepAll,
    BreakWord,
    Manual,
    AutoPhrase,
};

// hyphens (css-text-3 §6.1): none offers no break at a soft hyphen, manual
// breaks at the soft hyphens the text holds, and auto would add the places
// a dictionary finds — with none here, it hyphenates as manual does.
enum class Hyphens : std::uint8_t {
    None,
    Manual,
    Auto,
};

// font-kerning (css-fonts-4 §6.4): auto and normal read the font's
// kerning tables, none leaves every pair at its advance.
enum class FontKerning : std::uint8_t {
    Auto,
    Normal,
    None,
};

// font-feature-settings (css-fonts-4 §6.12): one OpenType feature tag, its
// four characters packed big-endian as the font's tables write them, and
// the value it is set to (0 off, 1 on, n the n-th alternate).
struct FontFeature {
    std::uint32_t tag = 0;
    std::uint32_t value = 1;
    bool operator==(FontFeature const&) const = default;
};

// font-variant-caps (css-fonts-4 §6.6), in the grammar's order.
enum class FontVariantCaps : std::uint8_t {
    Normal,
    SmallCaps,
    AllSmallCaps,
    PetiteCaps,
    AllPetiteCaps,
    Unicase,
    TitlingCaps,
};

// font-variant-position (css-fonts-4 §6.5).
enum class FontVariantPosition : std::uint8_t {
    Normal,
    Sub,
    Super,
};

// The longhands of font-variant (css-fonts-4 §6.4 to §6.11) as computed:
// each a set of the keywords written, 0 (no bit) for `normal`.
struct FontVariant {
    // font-variant-ligatures (§6.4).
    static constexpr std::uint16_t ligatures_none = 1 << 0;
    static constexpr std::uint16_t common_ligatures = 1 << 1;
    static constexpr std::uint16_t no_common_ligatures = 1 << 2;
    static constexpr std::uint16_t discretionary_ligatures = 1 << 3;
    static constexpr std::uint16_t no_discretionary_ligatures = 1 << 4;
    static constexpr std::uint16_t historical_ligatures = 1 << 5;
    static constexpr std::uint16_t no_historical_ligatures = 1 << 6;
    static constexpr std::uint16_t contextual = 1 << 7;
    static constexpr std::uint16_t no_contextual = 1 << 8;
    // font-variant-numeric (§6.7).
    static constexpr std::uint8_t lining_nums = 1 << 0;
    static constexpr std::uint8_t oldstyle_nums = 1 << 1;
    static constexpr std::uint8_t proportional_nums = 1 << 2;
    static constexpr std::uint8_t tabular_nums = 1 << 3;
    static constexpr std::uint8_t diagonal_fractions = 1 << 4;
    static constexpr std::uint8_t stacked_fractions = 1 << 5;
    static constexpr std::uint8_t ordinal = 1 << 6;
    static constexpr std::uint8_t slashed_zero = 1 << 7;
    // font-variant-east-asian (§6.10).
    static constexpr std::uint16_t jis78 = 1 << 0;
    static constexpr std::uint16_t jis83 = 1 << 1;
    static constexpr std::uint16_t jis90 = 1 << 2;
    static constexpr std::uint16_t jis04 = 1 << 3;
    static constexpr std::uint16_t simplified = 1 << 4;
    static constexpr std::uint16_t traditional = 1 << 5;
    static constexpr std::uint16_t full_width = 1 << 6;
    static constexpr std::uint16_t proportional_width = 1 << 7;
    static constexpr std::uint16_t ruby = 1 << 8;

    std::uint16_t ligatures = 0;
    FontVariantCaps caps = FontVariantCaps::Normal;
    std::uint8_t numeric = 0;
    std::uint16_t east_asian = 0;
    FontVariantPosition position = FontVariantPosition::Normal;
    // font-variant-alternates (§6.8): its value in the grammar's order
    // (empty for normal), and whether historical-forms is in it. The
    // functional values name @font-feature-values entries.
    std::string alternates;
    bool historical_forms = false;

    bool operator==(FontVariant const&) const = default;
};

// overflow-wrap (css-text-3 §5.5): whether a word too wide for a line is
// sliced where it must be — break-word and anywhere — or left to overflow
// (normal). Only anywhere's slices count toward a min-content width.
enum class OverflowWrap : std::uint8_t {
    Normal,
    BreakWord,
    Anywhere,
};

// line-break (css-text-3 §5.3). auto and strict keep a small kana from
// starting a line, loose and normal let it, and anywhere breaks around
// every character; the rest of what loose relaxes is not written.
enum class LineBreakMode : std::uint8_t {
    Auto,
    Loose,
    Normal,
    Strict,
    Anywhere,
};

enum class BorderStyle : std::uint8_t {
    None,
    // hidden: nothing is drawn, as with none — but in the collapsing
    // border model it beats every other border at its edge, and it is the
    // only way to take one away.
    Hidden,
    Solid,
    Dotted,
    Dashed,
    Double,
    Groove,
    Ridge,
    Inset,
    Outset,
};

// Whether a border or outline of this style draws anything (given a width).
constexpr bool border_style_draws(BorderStyle style)
{
    return style != BorderStyle::None && style != BorderStyle::Hidden;
}

// css-text-3 §2.1: what the rendered text is turned into, without touching
// the document. `math-auto` (css-text-4, for MathML) draws a text node of
// one character as its mathematical italic form. `full-width` and
// `full-size-kana` are not written.
enum class TextTransform : std::uint8_t {
    None,
    Capitalize,
    Uppercase,
    Lowercase,
    MathAuto,
};

// css-text-decor-4 §2: the lines a box decorates its text with, as bits
// (none is no bit); blink is accepted and, as the specification allows,
// never drawn.
namespace DecorationLine {
inline constexpr std::uint8_t Underline = 1;
inline constexpr std::uint8_t Overline = 2;
inline constexpr std::uint8_t LineThrough = 4;
inline constexpr std::uint8_t Blink = 8;
// Each stands alone, and is drawn the engine's own way (§2.1).
inline constexpr std::uint8_t SpellingError = 16;
inline constexpr std::uint8_t GrammarError = 32;
}

enum class DecorationStyle : std::uint8_t {
    Solid,
    Double,
    Dotted,
    Dashed,
    Wavy,
};

// text-decoration-thickness and text-underline-offset: `auto`, `from-font`
// (thickness alone), a length in px, or a percentage of 1em, kept as one
// (its computed value) and taken against the decorating box's font size.
struct DecorationLength {
    enum class Kind : std::uint8_t {
        Auto,
        FromFont,
        Length,
        Percent,
    };
    Kind kind = Kind::Auto;
    float value = 0; // px, or percent
    float plus = 0; // Kind::Percent: the px added to it, calc(50% + 2px)
    bool operator==(DecorationLength const&) const = default;
    float px_at(float font_size) const { return kind == Kind::Percent ? value / 100.0f * font_size + plus : value; }
};

// text-underline-position (css-text-decor-4 §4.1), as bits: none is `auto`.
namespace UnderlinePosition {
inline constexpr std::uint8_t FromFont = 1;
inline constexpr std::uint8_t Under = 2;
inline constexpr std::uint8_t Left = 4;
inline constexpr std::uint8_t Right = 8;
}

enum class SkipInk : std::uint8_t {
    Auto,
    None,
    All,
};

// One box's decoration as it reaches the text it decorates (§2.1): drawn in
// the decorating box's color, style and thickness, at its underline offset
// and position, across every in-flow descendant's text. `font_size` is the
// decorating box's, which a percentage thickness or offset is taken against.
struct Decoration {
    std::uint8_t lines = 0;
    DecorationStyle style = DecorationStyle::Solid;
    Color color;
    DecorationLength thickness;
    DecorationLength offset;
    std::uint8_t position = 0;
    float font_size = 16;
    // Whether the lines sit at each line box's own baseline: a block
    // container's always do, and an inline box's do while neither it nor
    // an inline box around it is raised or lowered by vertical-align
    // (otherwise they sit at the baseline of the text they cross).
    bool on_line_baseline = false;
    // Whether the box is a block, whose lines are drawn as the root inline
    // box of each line would draw them.
    bool of_block = false;
    // text-decoration-inset: what the lines give up at the box's ends (or
    // take, below 0): on every line it is broken over when its breaks are
    // cloned. Its ends are the right and the left one when `rtl`.
    std::optional<DecorationInset> inset {};
    bool cloned = false;
    bool rtl = false;
    bool operator==(Decoration const&) const = default;
};

struct LineHeight {
    enum class Kind : std::uint8_t {
        Normal,
        Number, // multiplies font-size
        Px,
    };
    Kind kind = Kind::Normal;
    float value = 0;

    bool operator==(LineHeight const&) const = default;
};

// initial-letter (css-inline-3 §7.3): how many lines tall the first letter
// is made, and how many it sinks into: as many as it is tall (a dropped
// initial, which is also what leaving the sink out means), one (a raised
// initial) or a number of its own. A size of 0 is `normal`: no initial
// letter. The computed value keeps the keyword as written.
struct InitialLetter {
    enum class Sink : std::uint8_t { Omitted, Drop, Raise, Lines };
    float size = 0;
    Sink sink = Sink::Omitted;
    int lines = 0;
    constexpr int sunk() const
    {
        if (sink == Sink::Lines)
            return lines;
        return sink == Sink::Raise ? 1 : size < 2 ? 1 : static_cast<int>(size);
    }
    bool operator==(InitialLetter const&) const = default;
};

// The baselines a box can be aligned by (css-inline-3 §4.1, the
// <baseline-metric>s). `Baseline` is alignment-baseline's own keyword, the
// dominant baseline of the box around, and dominant-baseline's `auto`: the
// alphabetic baseline, or the central one down a page of upright text.
enum class BaselineMetric : std::uint8_t {
    Baseline,
    TextBottom,
    Alphabetic,
    Ideographic,
    Middle,
    Central,
    Mathematical,
    Hanging,
    TextTop,
};

// How an inline-level box sits on its line (css-inline-3 §4.2), the three
// longhands vertical-align is the shorthand of: which of its baselines is
// matched to the same one of the box around it (alignment-baseline); how
// it is moved from there (baseline-shift) — raised by a length (a
// percentage of its own line height) or to the superscript or subscript
// position, or set against the line box's top, center or bottom instead;
// and which of an atomic box's baseline sets it is aligned by
// (baseline-source).
struct VerticalAlign {
    enum class Shift : std::uint8_t {
        Length, // raised by `offset`; negative lowers
        Sub,
        Super,
        Top,
        Center,
        Bottom,
    };
    enum class Source : std::uint8_t {
        Auto,
        First,
        Last,
    };
    BaselineMetric alignment = BaselineMetric::Baseline;
    Shift shift = Shift::Length;
    LengthPercent offset = LengthPercent::px(0);
    Source source = Source::Auto;
    // Set against the line box rather than a baseline.
    constexpr bool line_relative() const { return shift == Shift::Top || shift == Shift::Center || shift == Shift::Bottom; }
    // On the baseline of the box around it, unmoved: the initial value
    // (which of an atomic box's baselines that is, is beside the point).
    constexpr bool on_baseline() const
    {
        return alignment == BaselineMetric::Baseline && shift == Shift::Length && offset.kind == LengthPercent::Kind::Px
            && offset.value == 0;
    }
};

// --- Grid ---------------------------------------------------------------------

// One side of a grid track's sizing function (css-grid-1 §7.2.3): a
// length or percentage (of the container's content box in that axis; auto
// when that is indefinite), a flexible fr factor, or a content-based
// keyword.
struct TrackBreadth {
    enum class Kind : std::uint8_t {
        Length,
        Flex,
        Auto,
        MinContent,
        MaxContent,
    };
    Kind kind = Kind::Auto;
    LengthPercent length = LengthPercent::px(0); // Length
    float fr = 0; // Flex

    bool is_intrinsic() const
    {
        return kind == Kind::Auto || kind == Kind::MinContent || kind == Kind::MaxContent;
    }
    bool is_flexible() const { return kind == Kind::Flex; }
    bool is_fixed() const { return kind == Kind::Length; }
};

// A track's sizing function: a minimum and a maximum. One value stands for
// both; a flex factor alone has an auto minimum; fit-content(l) is
// minmax(auto, max-content) capped at l.
struct TrackSize {
    TrackBreadth min;
    TrackBreadth max;
    std::optional<LengthPercent> fit_content; // the cap, when the track is fit-content()
};

// grid-template-columns and -rows: the explicit tracks with their line
// names — the names before each track, and after the last — and the
// auto-repeat when there is one: repeat(auto-fill | auto-fit, ...) is
// expanded at layout to as many repetitions as fit the container.
struct GridTrackList {
    struct Track {
        std::vector<std::string> names; // the line names before this track
        TrackSize size;
    };
    std::vector<Track> tracks; // integer repeats already expanded
    std::vector<std::string> trailing_names; // after the last track
    enum class AutoRepeat : std::uint8_t {
        None,
        Fill,
        Fit, // like fill, but the empty repetitions collapse to nothing
    };
    AutoRepeat auto_repeat = AutoRepeat::None;
    std::size_t auto_repeat_at = 0; // the repetitions go before this track index
    std::vector<std::string> auto_repeat_leading_names; // before the first repetition
    std::vector<Track> auto_repeat_tracks; // one repetition, names as written
    std::vector<std::string> auto_repeat_trailing_names; // after each repetition
    // subgrid <line-name-list>? (css-grid-2 §9): the tracks are the parent
    // grid's; the lists name the subgrid's lines from its first, with a
    // repeat(auto-fill, …) of lists going at `subgrid_fill_at` when there
    // is one.
    bool subgrid = false;
    std::vector<std::vector<std::string>> subgrid_names;
    std::size_t subgrid_fill_at = 0;
    std::vector<std::vector<std::string>> subgrid_fill_names;

    bool empty() const { return !subgrid && tracks.empty() && auto_repeat == AutoRepeat::None; }
};

// grid-template-areas: the named areas, each a rectangle of cells in
// 1-based lines with the end exclusive, and the grid the strings span.
struct GridAreas {
    struct Area {
        std::string name;
        int row_start = 1;
        int row_end = 2;
        int column_start = 1;
        int column_end = 2;
    };
    std::vector<Area> areas;
    int rows = 0;
    int columns = 0;
};

// grid-row-start and its three siblings (css-grid-1 §8.3): auto; a line by
// number (negative counts back from the last explicit line), the nth line
// with a name, or a name alone (its area's edge, else the first line so
// named); or a span of so many tracks, or up to the nth line with a name.
struct GridLine {
    enum class Kind : std::uint8_t {
        Auto,
        Line, // number (nonzero), and the name when one was written
        Name, // a name alone
        Span, // number ≥ 1, and the name when one was written
    };
    Kind kind = Kind::Auto;
    int number = 0;
    std::string name;

    bool is_auto() const { return kind == Kind::Auto; }
};

enum class GridAutoFlow : std::uint8_t {
    Row,
    Column,
    RowDense,
    ColumnDense,
};

// grid-lanes-direction (css-grid-3): normal | [ row | column ] &&
// track-reverse? && fill-reverse?
struct GridLanesDirection {
    enum class Axis : std::uint8_t {
        Normal,
        Row, // the lanes are rows: items stack along the inline axis
        Column, // the lanes are columns: items stack down the block axis
    };
    Axis axis = Axis::Normal;
    bool track_reverse = false;
    bool fill_reverse = false;

    bool operator==(GridLanesDirection const&) const = default;
};

// flow-tolerance: normal | <length-percentage [0,∞]> | infinite.
struct FlowTolerance {
    enum class Kind : std::uint8_t {
        Normal, // 1em in grid lanes layout
        Length,
        Infinite,
    };
    Kind kind = Kind::Normal;
    LengthPercent length;
};

// --- Backgrounds ----------------------------------------------------------------

// A color stop of a gradient: its color and, when written, where it sits
// along the gradient line.
struct GradientStop {
    Color color;
    // A color hint (css-images-4 §3.5.3) instead of a stop: where, between
    // the stops on either side, their middle color falls.
    bool hint = false;
    std::optional<LengthPercent> position;
    // The color before it was mapped into sRGB, as sRGB-encoded r, g, b
    // (past 0..1 when outside the gamut) and alpha: what a mix in another
    // space starts from (css-color-4 §13: mapped only for display).
    std::array<float, 4> wide { 0, 0, 0, 1 };
};

// A gradient image (css-images-3): linear along an angle or toward a side
// or corner, or radial from a point; its color stops; repeating or not.
struct Gradient {
    enum class Kind : std::uint8_t {
        Linear,
        Radial,
        Conic,
    };
    Kind kind = Kind::Linear;
    bool repeating = false;
    // Linear: the angle in degrees (0 points up, 90 right; 180, down, is
    // the default), or the corner the line points at. Conic: where its
    // turn starts, 0 unless written.
    float angle = 180;
    enum class Corner : std::uint8_t {
        None,
        TopLeft,
        TopRight,
        BottomRight,
        BottomLeft,
    };
    Corner corner = Corner::None;
    // Radial: the shape, how far it reaches, and its center.
    enum class Shape : std::uint8_t {
        Ellipse,
        Circle,
    };
    Shape shape = Shape::Ellipse;
    enum class Extent : std::uint8_t {
        FarthestCorner,
        ClosestSide,
        ClosestCorner,
        FarthestSide,
    };
    Extent extent = Extent::FarthestCorner;
    // A size written out: the circle's radius, or the ellipse's two.
    std::optional<LengthPercent> radius_x;
    std::optional<LengthPercent> radius_y;
    LengthPercent center_x = LengthPercent::percent_of(50);
    LengthPercent center_y = LengthPercent::percent_of(50);
    std::vector<GradientStop> stops;
    // The <color-interpolation-method> (css-images-4 §3.4): the space the
    // stops mix in and the hue method, as css::InterpolationSpace and
    // css::HueInterpolation; sRGB unless written, or OKLab when a stop is
    // written in a color syntax past the legacy ones.
    std::uint8_t interpolation_space = 0;
    std::uint8_t hue_interpolation = 0;
    // Whether the method is said back: one that was written and is not
    // what its stops would have had without it.
    bool method_said = false;
    // Written with one color stop alone (css-images-4 §3.5): a flat color,
    // kept as two stops of it for the painter.
    bool single_stop = false;
};

struct ImageSet;
struct CrossFade;

// One background image: a picture by its resolved URL, or a gradient;
// neither for none.
struct BackgroundImage {
    std::string url;
    std::shared_ptr<Gradient const> gradient;
    // How many of the picture's pixels make one of its own px, where
    // image-set() says.
    float resolution = 1;
    // image(<color>) (css-images-4 §2.3): a picture of one color with no
    // size of its own, kept as the gradient of that one stop.
    bool flat = false;
    // What an image-set() was written with: the option chosen is the image
    // above, the rest are kept to be said back.
    std::shared_ptr<ImageSet const> set;
    // A cross-fade() of pictures. One of colors alone is the gradient above,
    // of the color they make.
    std::shared_ptr<CrossFade const> fade;

    bool none() const { return url.empty() && !gradient; }
    // The same URL, or the very same gradient: two gradients written alike
    // apart compare unequal, which costs a restyle and nothing else.
    bool operator==(BackgroundImage const& other) const
    {
        return url == other.url && gradient == other.gradient && resolution == other.resolution && set == other.set && fade == other.fade;
    }
};

// image-set() (css-images-4 §2.4) as written: each option's image, its
// resolution in dppx and the type it claims.
struct ImageSet {
    struct Option {
        BackgroundImage image;
        float resolution = 1;
        std::optional<std::string> type;
    };
    std::vector<Option> options;
};

// cross-fade() (css-images-4 §2.6): images laid over one another, each at
// its percentage where it has one.
struct CrossFade {
    struct Part {
        BackgroundImage image; // a color is the flat picture of it
        bool color = false; // written as a color, not as image()
        std::optional<float> percent;
    };
    std::vector<Part> parts;
};

enum class BackgroundRepeat : std::uint8_t {
    Repeat,
    // As many whole tiles as fit, the room left over shared out between
    // them so the first and last touch the edges.
    Space,
    // As many tiles as fit, the image stretched in that direction so a
    // whole number of them fills the area exactly.
    Round,
    NoRepeat,
};

struct BackgroundRepeatPair {
    BackgroundRepeat x = BackgroundRepeat::Repeat;
    BackgroundRepeat y = BackgroundRepeat::Repeat;
};

// What a background layer stays put against (css-backgrounds-3 §2.5): the
// box, the viewport, or what the box holds, which scrolls.
enum class BackgroundAttachment : std::uint8_t { Scroll, Fixed, Local };

enum class BackgroundBox : std::uint8_t {
    BorderBox,
    PaddingBox,
    ContentBox,
    Text, // background-clip alone (css-backgrounds-4 §2.2): the ink of the box's text
};

// How a box's picture, or one layer of its background, is mixed with what
// lies under it (compositing-1 §3.1, §3.4 and §10).
enum class BlendMode : std::uint8_t {
    Normal,
    Multiply,
    Screen,
    Overlay,
    Darken,
    Lighten,
    ColorDodge,
    ColorBurn,
    HardLight,
    SoftLight,
    Difference,
    Exclusion,
    Hue,
    Saturation,
    Color,
    Luminosity,
    PlusLighter, // mix-blend-mode alone
};
inline constexpr std::string_view blend_mode_keywords[] = { "normal", "multiply", "screen", "overlay", "darken", "lighten",
    "color-dodge", "color-burn", "hard-light", "soft-light", "difference", "exclusion", "hue", "saturation", "color",
    "luminosity", "plus-lighter" };

// border-image (css-backgrounds-3 §6): a picture cut in nine and drawn in
// place of the border's styles. Sides are top, right, bottom, left.
struct BorderImage {
    enum class Repeat : std::uint8_t { Stretch, Repeat, Round, Space };
    // A slice in the picture's pixels or a percentage of its side; a width
    // as so many of the border's own, a length, or (auto) the slice's size;
    // an outset as so many of the border's widths, or a length.
    struct Measure {
        enum class Kind : std::uint8_t { Number, Length, Auto };
        Kind kind = Kind::Number;
        float number = 0;
        LengthPercent length;
    };
    BackgroundImage source;
    std::array<Measure, 4> slice = whole();
    bool fill = false;
    std::array<Measure, 4> width = ones();
    std::array<Measure, 4> outset {};
    Repeat repeat_x = Repeat::Stretch;
    Repeat repeat_y = Repeat::Stretch;

    static std::array<Measure, 4> whole()
    {
        std::array<Measure, 4> sides;
        sides.fill(Measure { Measure::Kind::Length, 0, LengthPercent::percent_of(100) });
        return sides;
    }
    static std::array<Measure, 4> ones()
    {
        std::array<Measure, 4> sides;
        sides.fill(Measure { Measure::Kind::Number, 1, {} });
        return sides;
    }
};

struct BackgroundSize {
    enum class Kind : std::uint8_t {
        Auto,
        Cover,
        Contain,
        Lengths, // width and height, either auto
    };
    Kind kind = Kind::Auto;
    LengthPercent width = LengthPercent::auto_value();
    LengthPercent height = LengthPercent::auto_value();
};

// Where an image's box sits in the positioning area: percentages place
// the image's point at the area's same point.
struct BackgroundPosition {
    LengthPercent x = LengthPercent::percent_of(0);
    LengthPercent y = LengthPercent::percent_of(0);
};

// user-select (css-ui-4 §6.1): whether, and how, a box's text is picked up
// by a selection the reader makes.
enum class UserSelect : std::uint8_t { Auto, Text, None, Contain, All };

// CSS masks (css-masking-1 §6): layers of images, laid out as background
// layers are, whose alpha (or luminance) is how much of the box shows.
enum class MaskMode : std::uint8_t { MatchSource, Alpha, Luminance };

// The box a mask layer is placed in or cut to (css-masking-1 §6.4, §6.5).
// A box that is not SVG takes its content box for fill-box and its border
// box for stroke-box and view-box. No-clip is for the cut alone.
enum class MaskBox : std::uint8_t { BorderBox, PaddingBox, ContentBox, MarginBox, FillBox, StrokeBox, ViewBox, NoClip };

// How a layer joins the layers below it (css-masking-1 §6.7): the four of
// mask-composite, which are Porter-Duff's source-over, source-out,
// source-in and xor, then the rest of the operators -webkit-mask-composite
// also names.
enum class MaskComposite : std::uint8_t {
    Add,
    Subtract,
    Intersect,
    Exclude,
    Clear,
    Copy,
    SourceAtop,
    DestinationOver,
    DestinationIn,
    DestinationOut,
    DestinationAtop,
    PlusLighter,
};

struct Masks {
    // The first layer is the one on top. The other lists repeat to the
    // number of images, as the background lists do.
    std::vector<BackgroundImage> images { BackgroundImage {} };
    std::vector<MaskMode> modes { MaskMode::MatchSource };
    std::vector<BackgroundRepeatPair> repeats { BackgroundRepeatPair {} };
    std::vector<BackgroundPosition> positions { BackgroundPosition {} };
    std::vector<BackgroundSize> sizes { BackgroundSize {} };
    std::vector<MaskBox> origins { MaskBox::BorderBox };
    std::vector<MaskBox> clips { MaskBox::BorderBox };
    std::vector<MaskComposite> composites { MaskComposite::Add };

    // Whether any layer has an image: with none, the box is not masked.
    bool any() const
    {
        for (BackgroundImage const& image : images) {
            if (!image.none())
                return true;
        }
        return false;
    }
};

struct BorderSide {
    float width = 0; // px, already zeroed when style is None
    BorderStyle style = BorderStyle::None;
    Color color; // defaults to currentColor at application time
    // The color was never written: it is currentColor, the element's own
    // color — and inherits as that keyword, not as the resolved color.
    bool current_color = true;
};

// One corner's two radii: the horizontal one measured along the border
// box's width, the vertical one along its height, so a percentage in
// each resolves against that side. Either at zero squares the corner.
struct CornerRadius {
    LengthPercent x = LengthPercent::px(0);
    LengthPercent y = LengthPercent::px(0);

    bool is_zero() const
    {
        auto const nothing = [](LengthPercent const& length) {
            return length.value == 0 && length.percent == 0;
        };
        return nothing(x) || nothing(y);
    }
};

// A color a property may also leave to the engine (`auto`), or to the
// element's own color, whatever that is where it is inherited to.
struct ChosenColor {
    enum class Kind : std::uint8_t { Auto, Current, Own };
    Kind kind = Kind::Auto;
    Color color;
    Color value_or(Color automatic, Color current) const
    {
        return kind == Kind::Own ? color : kind == Kind::Current ? current : automatic;
    }
    bool operator==(ChosenColor const&) const = default;
};

struct ComputedStyle {
    // Box model.
    Display display = Display::Inline;
    LengthPercent width = LengthPercent::auto_value();
    LengthPercent height = LengthPercent::auto_value();
    // The bounds on the used size: auto means none for a maximum, and the
    // automatic minimum (zero, or a flex item's content) for a minimum.
    LengthPercent min_width = LengthPercent::auto_value();
    LengthPercent max_width = LengthPercent::auto_value();
    LengthPercent min_height = LengthPercent::auto_value();
    LengthPercent max_height = LengthPercent::auto_value();
    // Which box the six sizes above name.
    BoxSizing box_sizing = BoxSizing::ContentBox;
    AspectRatio aspect_ratio;
    // A replaced element's picture within its content box, and where in the
    // box it stands: the middle, unless the author says.
    ObjectFit object_fit = ObjectFit::Fill;
    LengthPercent object_position_x = LengthPercent::percent_of(50);
    LengthPercent object_position_y = LengthPercent::percent_of(50);
    std::shared_ptr<ObjectViewBox const> object_view_box; // null for none
    // Inherited: how the element's pictures are scaled, and whether they
    // are shown as stored, whatever way round their Exif block says they
    // were taken (image-orientation: none; from-image otherwise).
    ImageRendering image_rendering = ImageRendering::Auto;
    bool image_orientation_none = false;
    // image-resolution (css-images-4 §5.1), inherited: how many of a raster
    // picture's pixels make one CSS px. `from_image` takes what the picture
    // says of itself where it says anything; `snap` moves the answer to the
    // nearest that puts its pixels on whole device pixels.
    struct ImageResolution {
        float dppx = 1;
        bool from_image = false;
        bool snap = false;
        bool operator==(ImageResolution const&) const = default;
        // The pixels per CSS px of a picture that says `own` of itself (0
        // for nothing), on a screen of `device` device px per CSS px.
        float of(float own, float device) const
        {
            float resolution = from_image && own > 0 ? own : dppx > 0 ? dppx : 1.0f;
            if (snap && device > 0) {
                float const each = device / resolution; // device px to one of its pixels
                resolution = each >= 1 ? device / std::round(each) : device * std::max(1.0f, std::round(1 / each));
            }
            return resolution;
        }
        bool usual() const { return dppx == 1 && !from_image && !snap; }
    };
    ImageResolution image_resolution;
    LengthPercent margin_top = LengthPercent::px(0);
    LengthPercent margin_right = LengthPercent::px(0);
    LengthPercent margin_bottom = LengthPercent::px(0);
    LengthPercent margin_left = LengthPercent::px(0);
    LengthPercent padding_top = LengthPercent::px(0);
    LengthPercent padding_right = LengthPercent::px(0);
    LengthPercent padding_bottom = LengthPercent::px(0);
    LengthPercent padding_left = LengthPercent::px(0);
    BorderSide border_top;
    BorderSide border_right;
    BorderSide border_bottom;
    BorderSide border_left;
    // css-ui-4 §3: the outline, drawn around the border box, `offset`
    // outside it, taking no room. `automatic` is outline-style: auto, the
    // platform's focus ring. The width is the used one: 0 with no style.
    struct Outline {
        float width = 3; // medium
        BorderStyle style = BorderStyle::None;
        bool automatic = false;
        Color color;
        bool current_color = true;
        float offset = 0;
    };
    Outline outline;
    // css-backgrounds-3 §7.1: the shadows the box casts, outer and inset,
    // in the order written; null for none. Shared: most boxes cast none.
    std::shared_ptr<Shadows const> box_shadow;
    // The four corners' radii, clockwise from the top left.
    CornerRadius border_top_left_radius;
    CornerRadius border_top_right_radius;
    CornerRadius border_bottom_right_radius;
    CornerRadius border_bottom_left_radius;
    Float floating = Float::None;
    Clear clear = Clear::None;
    // Whether the box clips at all — either axis is enough, and layout
    // asks only this much — and what each axis was left holding.
    Overflow overflow = Overflow::Visible;
    Overflow overflow_x = Overflow::Visible;
    Overflow overflow_y = Overflow::Visible;
    // overflow applies to block containers, not to table rows and row
    // groups (they lay out as blocks until tables land, but never clip).
    bool overflow_applies = true;
    // On the root element's style alone: the overflow the viewport took
    // from it, or from body when the root's own was visible (CSS 2.1
    // §11.1.1) — the element it came from computes to visible after that,
    // and this is where what it said is kept. `hidden` and `clip` here mean
    // the reader cannot move the page; a script still can under `hidden`.
    Overflow viewport_overflow_x = Overflow::Visible;
    Overflow viewport_overflow_y = Overflow::Visible;

    // Tables. The border model, the gutters between cells in the separated
    // model, the caption's side and empty cells' painting inherit; the
    // layout algorithm does not.
    BorderCollapse border_collapse = BorderCollapse::Separate;
    LengthPercent border_spacing_horizontal = LengthPercent::px(0);
    LengthPercent border_spacing_vertical = LengthPercent::px(0);
    CaptionSide caption_side = CaptionSide::Top;
    EmptyCells empty_cells = EmptyCells::Show;
    TableLayout table_layout = TableLayout::Auto;

    // Positioning: the scheme, the four offsets (auto = not written), and
    // z-index (nullopt = auto).
    Position position = Position::Static;
    LengthPercent top = LengthPercent::auto_value();
    LengthPercent right = LengthPercent::auto_value();
    LengthPercent bottom = LengthPercent::auto_value();
    LengthPercent left = LengthPercent::auto_value();
    std::optional<int> z_index;
    // An absolutely positioned box that was inline-level before §9.7 made
    // it a block: its static position is where the inline box would have
    // begun.
    bool blockified = false;

    // A control's look: its appearance, and whether the page itself (not
    // the built-in sheet) gave it a background or a border — either of
    // which takes the built-in face away, as it does in every engine.
    Appearance appearance = Appearance::None;
    bool author_decorated = false;
    // Which of the two: a field keeps the half of its face the page left it.
    bool author_border = false;
    bool author_background = false;

    // Hiding: visibility is inherited and keeps the box's room; opacity is
    // not, and at zero hides the box and everything in it (between zero and
    // one the box paints as if opaque until group compositing lands).
    Visibility visibility = Visibility::Visible;
    float opacity = 1;
    // pointer-events (SVG 2 §15.6, as every engine applies it to boxes):
    // `none` takes the box and its words out from under the pointer — what
    // it covers answers instead. Inherited, so a child says `auto` to come
    // back. The values SVG adds for its own shapes all mean the pointer is
    // heard, as `auto` does on a box.
    bool pointer_events = true;
    // Which keyword said so, for the computed value: an index into
    // pointer_events_keywords (0 is `auto`; `none` is the flag above).
    std::uint8_t pointer_events_keyword = 0;
    static constexpr std::string_view pointer_events_keywords[] = { "auto", "visiblePainted", "visibleFill",
        "visibleStroke", "visible", "painted", "fill", "stroke", "bounding-box", "all" };
    // cursor (CSS UI 4 §8.1.1): the pointer's shape over the box, by
    // keyword. `auto` leaves it to what is under the pointer: an I-beam
    // over text, a hand over a link, an arrow elsewhere. An image in the
    // list is passed over for the keyword that must end the list.
    // Inherited.
    Cursor cursor = Cursor::Auto;
    // interactivity (CSS UI 4; HTML's `inert` is `[inert] { interactivity:
    // inert }` in the UA sheet): an inert box is out of the reader's reach —
    // not under the pointer, not focused, not found by find in page, not
    // selected. Inherited.
    bool inert = false;

    // Transforms (css-transforms-1 and -2): `transform`, `translate`,
    // `rotate`, `scale`, their origin and the rest, held apart and null
    // until one of them is written. They move, turn and stretch the box as
    // drawn, after layout and without touching the flow; a box with any of
    // the first four is a stacking context.
    std::shared_ptr<Transforms const> transforms;
    // (No part of a ruby but the ruby itself is transformable: they are
    // neither boxes laid out as blocks are nor atomic, css-transforms-1 §2.)
    bool transformed() const { return transforms && transforms->any() && (ruby_role == RubyRole::None || ruby_role == RubyRole::Ruby); }

    // isolation (compositing-1 §3.3): `isolate` makes the box a stacking
    // context and changes nothing else about it.
    bool isolate = false;
    // mix-blend-mode (compositing-1 §3.1): how the box, as one picture, is
    // mixed with what its stacking context has painted under it. A box with
    // one is a stacking context.
    BlendMode mix_blend = BlendMode::Normal;
    // perspective (css-transforms-2 §9): how far the viewer stands from the
    // box's plane, for its children turned in three dimensions, in px; none
    // by default. A box with one is a stacking context and holds the
    // positioned boxes inside it, fixed ones too.
    std::optional<float> perspective;
    // contain (css-contain-2 §2): a set of the Contain bits below. Layout
    // and paint containment make the box a formatting context of its own,
    // a stacking context, and the holder of every positioned box inside.
    static constexpr std::uint8_t contain_size = 1;
    static constexpr std::uint8_t contain_inline_size = 2;
    static constexpr std::uint8_t contain_layout = 4;
    static constexpr std::uint8_t contain_style = 8;
    static constexpr std::uint8_t contain_paint = 16;
    std::uint8_t contain = 0;
    // contain-intrinsic-size (css-sizing-4 §6): the size a box under size
    // containment takes on an axis in place of its content's, in px; none
    // (nullopt) is zero. `auto` asks for the last size the box was laid
    // out at, which no layout here remembers yet: the length stands.
    struct ContainIntrinsic {
        std::optional<float> length;
        bool automatic = false;
        bool operator==(ContainIntrinsic const&) const = default;
    };
    ContainIntrinsic contain_intrinsic_width;
    ContainIntrinsic contain_intrinsic_height;
    // content-visibility (css-contain-2 §4): hidden skips the box's
    // contents — nothing inside is laid out to be seen, painted or hit —
    // and sizes it as size containment does; auto contains layout, style
    // and paint and skips the contents of a box off screen, which a page
    // drawn whole never has.
    enum class ContentVisibility : std::uint8_t { Visible, Auto, Hidden };
    ContentVisibility content_visibility = ContentVisibility::Visible;
    // container-type (css-conditional-5 §6.1): a set of the bits below,
    // none being `normal`. A size container answers size queries on both
    // axes, an inline-size one on its inline axis; either is a query
    // container for the cq units. Each applies style and size (or
    // inline-size) containment, which used_contain() adds to `contain` —
    // not layout containment, which the specification dropped in 2023, so
    // a container holds no positioned boxes by being one; it does start a
    // formatting context of its own (layout's establishes_bfc).
    static constexpr std::uint8_t container_size = 1;
    static constexpr std::uint8_t container_inline_size = 2;
    static constexpr std::uint8_t container_scroll_state = 4;
    // css-anchor-position-2 §2.1: which fallback the box is in may be asked.
    static constexpr std::uint8_t container_anchored = 8;
    std::uint8_t container_type = 0;
    // container-name (css-conditional-5 §6.2): the names the box answers
    // to in @container, as written; none when empty.
    std::vector<std::string> container_names;
    // The containment the box is under: what `contain` says, and what its
    // content visibility and container type apply.
    std::uint8_t used_contain() const
    {
        std::uint8_t used = contain;
        if (content_visibility == ContentVisibility::Hidden)
            used = static_cast<std::uint8_t>((used & ~contain_inline_size) | contain_size);
        if (content_visibility != ContentVisibility::Visible)
            used |= contain_layout | contain_style | contain_paint;
        if ((container_type & container_size) != 0)
            used = static_cast<std::uint8_t>((used & ~contain_inline_size) | contain_size | contain_style);
        else if ((container_type & container_inline_size) != 0)
            used |= ((contain & contain_size) != 0 ? 0 : contain_inline_size) | contain_style;
        if ((container_type & container_anchored) != 0)
            used |= contain_style;
        // The parts of a ruby are under none but style containment
        // (css-contain-2 §3).
        if (ruby_role != RubyRole::None && ruby_role != RubyRole::Ruby)
            used &= contain_style;
        return used;
    }
    // Whether paint containment clips what the box holds to its padding
    // box (css-contain-2 §3.4): not for a box it has no effect on — a
    // non-atomic inline, a table-internal box other than a cell, or no box.
    bool paint_contained() const
    {
        if ((used_contain() & contain_paint) == 0)
            return false;
        if (display == Display::Inline || display == Display::Contents || display == Display::None)
            return false;
        return !is_table_internal(display) || display == Display::TableCell;
    }
    // will-change (css-will-change-1 §3): what the page says is about to
    // change, kept as written for its computed value; and what the hint
    // itself does — naming a property whose non-initial value would make
    // the box a stacking context, or the holder of the positioned boxes
    // inside it, makes it one now.
    std::shared_ptr<std::string const> will_change;
    bool will_change_stacks = false;
    bool will_change_contains = false;
    // filter and backdrop-filter (filter-effects-1 §4, filter-effects-2
    // §2): none without a list. A filtered box paints as one unit, through
    // its filters; one with a backdrop filter first passes what is behind
    // it through that list. Either makes the box a stacking context and
    // the holder of the positioned boxes inside it.
    std::shared_ptr<FilterList const> filter;
    std::shared_ptr<FilterList const> backdrop_filter;
    // clip-path (css-masking-1 §5.1): none without one.
    std::shared_ptr<ClipPath const> clip_path;
    // clip (CSS 2.1 §11.1.2, css-masking-1 §7.1): the rectangle an
    // absolutely positioned box and all it holds are cut to, each side an
    // offset from its border box's top or left edge, none being `auto`
    // (that edge of the border box); no rectangle for `clip: auto`.
    struct ClipRect {
        std::optional<float> top;
        std::optional<float> right;
        std::optional<float> bottom;
        std::optional<float> left;
        bool operator==(ClipRect const&) const = default;
    };
    std::optional<ClipRect> clip;
    // The mask layers (css-masking-1 §6): null while every mask property
    // holds its initial value. `masked()` says whether any layer has an
    // image, which is when the box paints through them.
    std::shared_ptr<Masks const> mask;
    bool masked() const { return mask && mask->any(); }
    // user-select as written, and its used value, which a selection
    // follows: auto settled against the parent's (css-ui-4 §6.1), so it is
    // never Auto.
    UserSelect user_select = UserSelect::Auto;
    UserSelect user_select_used = UserSelect::Text;
    bool selectable() const { return user_select_used != UserSelect::None; }
    // The scrolling properties (css/ScrollStyle.h), null while every one is
    // at its initial value; read through scroll_style_of.
    std::shared_ptr<ScrollStyle const> scroll;
    // shape-outside, shape-margin and shape-image-threshold
    // (css/ShapeOutside.h), null while all three are initial.
    std::shared_ptr<ShapeOutside const> shape_outside;
    // Anchor positioning's properties (css/AnchorStyle.h), null while all
    // are initial.
    std::shared_ptr<AnchorStyle const> anchor;
    // scroll-timeline-*, view-timeline-* and timeline-scope (css/Animation.h).
    std::shared_ptr<TimelineStyle const> timelines;
    // text-overflow, line-clamp's longhands, overflow-clip-margin and the
    // scroll marker properties (css/OverflowStyle.h), null while every one is
    // at its initial value; read through overflow_style_of.
    std::shared_ptr<OverflowStyle const> overflowing;
    // block-ellipsis (css-overflow-4 §5.2), which inherits: null for
    // no-ellipsis.
    std::shared_ptr<BlockEllipsis const> block_ellipsis;

    bool positioned() const { return position != Position::Static; }
    // Whether the box holds every positioned box inside it, the fixed ones
    // as well as the absolute (css-transforms-1 §3, css-contain-2 §3.3 and
    // §3.6, css-will-change-1 §3): a transformed box, one with a
    // perspective, one with layout or paint containment, one that says its
    // transform or perspective is about to change.
    bool contains_fixed() const
    {
        return transformed() || perspective.has_value() || will_change_contains || (used_contain() & (contain_layout | contain_paint)) != 0
            || filter != nullptr || backdrop_filter != nullptr;
    }
    // Whether the box is the containing block of the absolutely positioned
    // boxes inside it (css-position-3 §2.1): a positioned box, and one that
    // holds fixed boxes too.
    bool contains_absolute() const { return positioned() || contains_fixed(); }
    // Whether the box is a stacking context by something other than a
    // z-index: everything in it paints as one unit at its place.
    bool effects_stack() const
    {
        return opacity < 1 || transformed() || isolate || perspective.has_value() || will_change_stacks
            || (used_contain() & (contain_layout | contain_paint)) != 0 || paints_through_effects();
    }
    // Whether the box and everything in it is painted as one picture that
    // is then changed before it reaches the page: filtered, cut to a shape,
    // masked, or laid over a filtered backdrop.
    bool paints_through_effects() const
    {
        return filter != nullptr || backdrop_filter != nullptr || clip_path != nullptr || masked() || mix_blend != BlendMode::Normal;
    }
    bool out_of_flow() const { return position == Position::Absolute || position == Position::Fixed; }
    bool hidden() const { return visibility == Visibility::Hidden; }
    // Any corner curved: the box is painted as a rounded shape. A table
    // in the collapsing border model has square corners whatever its
    // radii say, and so does everything inside it — the borders it
    // shares with its neighbours have nowhere to curve to.
    bool rounded() const
    {
        if (border_collapse == BorderCollapse::Collapse
            && (is_table_display(display) || is_table_internal(display)))
            return false;
        return !border_top_left_radius.is_zero() || !border_top_right_radius.is_zero()
            || !border_bottom_right_radius.is_zero() || !border_bottom_left_radius.is_zero();
    }

    // Flex and grid containers and their items.
    FlexDirection flex_direction = FlexDirection::Row;
    // display: -webkit-box and -webkit-inline-box, the legacy flexible box
    // (css-overflow-4 §6.1): a flex container, a column one when
    // -webkit-box-orient is vertical, and a block container when vertical
    // with a line clamp — the form every page writes to clamp its text.
    bool webkit_box = false;
    bool webkit_box_vertical = false;
    // css-multicol-1 §3: the column width (nullopt for auto) and count (0
    // for auto). Either one set makes a block container a multi-column
    // container; a line clamp does not apply to one (css-overflow-4 §6).
    std::optional<float> column_width;
    int column_count = 0;
    bool multicol() const { return column_count > 0 || column_width.has_value(); }
    // §4: the rule drawn between columns that both hold content. Its width
    // reads as written whatever its style (csswg-drafts#11494), and draws
    // only with a style that draws.
    BorderSide column_rule { 3, BorderStyle::None, Color {}, true };
    // css-break-3 §3 and §4: where a fragmentation context may, must or
    // should not break. widows and orphans inherit.
    int orphans = 2;
    int widows = 2;
    // color-scheme (css-color-adjust-1 §2), inherited: the schemes the
    // element says it is fine being drawn in. `normal` names none. A value
    // that names any is kept as written (its keywords lower-cased), for
    // whoever reads it back; of the schemes only light and dark mean
    // anything here.
    struct ColorScheme {
        bool light = false;
        bool dark = false;
        bool only = false;
        std::shared_ptr<std::string const> written; // null for `normal`

        bool normal() const { return !written; }
        bool operator==(ColorScheme const& other) const
        {
            return light == other.light && dark == other.dark && only == other.only
                && ((!written && !other.written) || (written && other.written && *written == *other.written));
        }
    };
    ColorScheme color_scheme;
    // The scheme used for it (§2.1), by its color-scheme, the page's own
    // (<meta name=color-scheme>) and what the reader prefers: dark, or
    // light. The system colors, light-dark(), the canvas and the built-in
    // look of form controls go by it.
    bool dark_scheme = false;
    enum class BreakBetween : std::uint8_t { Auto, Avoid, AvoidPage, AvoidColumn, AvoidRegion, Page, Left, Right,
        Recto, Verso, Column, Region, Always, All };
    enum class BreakInside : std::uint8_t { Auto, Avoid, AvoidPage, AvoidColumn, AvoidRegion };
    BreakBetween break_before = BreakBetween::Auto;
    BreakBetween break_after = BreakBetween::Auto;
    BreakInside break_inside = BreakInside::Auto;
    // §5.1 column-fill and §6 column-span (`all` lifts the box out of the
    // columns, across all of them).
    enum class ColumnFill : std::uint8_t { Balance, Auto, BalanceAll };
    ColumnFill column_fill = ColumnFill::Balance;
    bool column_span_all = false;
    // css-break-3 §5.4: `clone` wraps each fragment of a box in its own
    // borders, padding and background; `slice` cuts the one box apart.
    bool box_decoration_clone = false;
    FlexWrap flex_wrap = FlexWrap::NoWrap;
    JustifyContent justify_content = JustifyContent::Normal;
    AlignItems align_items = AlignItems::Normal;
    AlignItems align_self = AlignItems::Auto;
    AlignContent align_content = AlignContent::Stretch;
    // The inline-axis counterparts of align-items and align-self: how a
    // grid item sits across its area's width.
    AlignItems justify_items = AlignItems::Normal;
    AlignItems justify_self = AlignItems::Auto;
    // The six as written, which is what each computes to: the keyword the
    // enums above fold, and the words beside it. `safe` gives the start
    // edge back when the subject does not fit, and `last` picks the far
    // edge when a baseline cannot be found.
    AlignmentWord justify_content_word;
    AlignmentWord align_content_word;
    AlignmentWord align_items_word;
    AlignmentWord justify_items_word;
    AlignmentWord align_self_word { AlignmentKeyword::Auto };
    AlignmentWord justify_self_word { AlignmentKeyword::Auto };
    float flex_grow = 0;
    float flex_shrink = 1;
    LengthPercent flex_basis = LengthPercent::auto_value();
    // The gutters; a percentage is of the container's content box in that
    // axis, zero while that is indefinite.
    LengthPercent row_gap = LengthPercent::px(0);
    LengthPercent column_gap = LengthPercent::px(0);
    // Whether each is `normal`, the initial value: zero here, as it is
    // everywhere but in multi-column layout, and still `normal` to a script.
    bool row_gap_normal = true;
    bool column_gap_normal = true;
    int order = 0;

    // Grid containers: the explicit tracks in each axis (null: none), the
    // named areas (null: none), the sizes of implicit tracks (null: auto),
    // and how auto-placed items flow. Shared, since they are set on one
    // element and never inherited.
    std::shared_ptr<GridTrackList const> grid_template_columns;
    std::shared_ptr<GridTrackList const> grid_template_rows;
    std::shared_ptr<GridAreas const> grid_template_areas;
    std::shared_ptr<std::vector<TrackSize> const> grid_auto_columns;
    std::shared_ptr<std::vector<TrackSize> const> grid_auto_rows;
    GridAutoFlow grid_auto_flow = GridAutoFlow::Row;
    // Grid lanes (css-grid-3): display grid-lanes and inline-grid-lanes
    // are grid containers (display Grid / InlineGrid) with this set, so
    // every rule about grid containers and their items holds for them.
    bool grid_lanes = false;
    // grid-lanes-direction: which axis holds the lanes (normal decides
    // from the templates), and whether placement runs from the last track
    // (track-reverse) or stacks from the far edge (fill-reverse).
    GridLanesDirection grid_lanes_direction;
    // grid-lanes-pack: dense backfills the gaps spanning items leave.
    bool grid_lanes_dense = false;
    // flow-tolerance (the draft's fit-tolerance): how near the shortest
    // lane another must be to count as tied.
    FlowTolerance flow_tolerance;
    // Grid items: where the item goes.
    GridLine grid_row_start;
    GridLine grid_row_end;
    GridLine grid_column_start;
    GridLine grid_column_end;

    // Text and inheritance-carried properties.
    Color color = Color::rgb(0, 0, 0);
    Color background_color = Color::rgba(0, 0, 0, 0);
    // Whether background-color is currentcolor: its computed value follows
    // color (css-color-4 §4.4), which a transition compares as such.
    bool background_color_current = false;
    // The background images (css-backgrounds-3), the first nearest the
    // viewer, and the lists the other background properties give them —
    // each repeated along the images when shorter. A null list is the
    // initial value: no image; repeat; 0% 0%; auto; padding-box; border-box.
    std::shared_ptr<std::vector<BackgroundImage> const> background_images;
    std::shared_ptr<std::vector<BackgroundRepeatPair> const> background_repeats;
    std::shared_ptr<std::vector<BackgroundPosition> const> background_positions;
    std::shared_ptr<std::vector<BackgroundSize> const> background_sizes;
    std::shared_ptr<std::vector<BackgroundBox> const> background_origins;
    // background-attachment, one per layer; null for scroll throughout.
    std::shared_ptr<std::vector<BackgroundAttachment> const> background_attachments;
    bool background_attached(BackgroundAttachment how) const
    {
        return background_attachments
            && std::find(background_attachments->begin(), background_attachments->end(), how) != background_attachments->end();
    }
    std::shared_ptr<std::vector<BackgroundBox> const> background_clips;
    std::shared_ptr<std::vector<BlendMode> const> background_blends;
    std::shared_ptr<BorderImage const> border_image; // null: every part of it at its initial value
    // Whether any layer, or the color, is cut to the box's text.
    bool background_clips_text() const
    {
        return background_clips && std::find(background_clips->begin(), background_clips->end(), BackgroundBox::Text) != background_clips->end();
    }
    float font_size = 16;
    int font_weight = 400; // 700+ paints bold
    int font_stretch = 100; // percent: 50 ultra-condensed to 200 ultra-expanded, 100 normal; picks among a family's faces
    FontStyle font_style = FontStyle::Normal;
    // The font-family list as written, generic names included; null is the
    // initial value (the default serif face). Shared down the tree.
    std::shared_ptr<std::vector<std::string> const> font_family;
    LineHeight line_height;
    VerticalAlign vertical_align; // not inherited
    BaselineMetric dominant_baseline = BaselineMetric::Baseline; // inherited; Baseline is `auto`
    InitialLetter initial_letter; // not inherited
    Direction direction = Direction::Ltr;
    WritingMode writing_mode = WritingMode::HorizontalTb;
    TextOrientation text_orientation = TextOrientation::Mixed;
    UnicodeBidi unicode_bidi = UnicodeBidi::Normal; // not inherited
    TextAlign text_align = TextAlign::Start;
    // text-align: -webkit-left, -webkit-center or -webkit-right, as <center>
    // and the align attribute say it (HTML §15.3.4): the block-level boxes
    // inside are aligned that way too, not the lines alone.
    bool text_align_blocks = false;
    TextAlignLast text_align_last = TextAlignLast::Auto;
    TextJustify text_justify = TextJustify::Auto;
    WhiteSpace white_space = WhiteSpace::Normal;
    TextWrapStyle text_wrap_style = TextWrapStyle::Auto;
    // text-box-trim (css-inline-3 §5.1; not inherited): 1 trims the start
    // of the box's first line, 2 the end of its last, 3 both.
    std::uint8_t text_box_trim = 0;
    TextEdge text_box_edge; // inherited
    TextEdge line_fit_edge; // inherited
    // -webkit-text-fill-color, -webkit-text-stroke-color and -width (the
    // Compatibility Standard §4.3): what the glyphs are filled with and
    // outlined in, currentColor when none is given. All inherited.
    // accent-color and caret-color (css-ui-4 §5, §6.1), inherited; the second
    // caret color is for the letter under a caret that covers one.
    ChosenColor accent_color;
    ChosenColor caret_color;
    ChosenColor caret_text_color;
    std::optional<Color> text_fill_color;
    std::optional<Color> text_stroke_color;
    float text_stroke_width = 0;
    Color text_ink() const { return text_fill_color.value_or(color); }
    Color text_stroke_ink() const { return text_stroke_color.value_or(color); }
    WordBreak word_break = WordBreak::Normal;
    Hyphens hyphens = Hyphens::Manual;
    // hyphenate-character: the string a hyphenated line ends with, UTF-8;
    // none for auto.
    std::optional<std::string> hyphenate_character;
    LineBreakMode line_break = LineBreakMode::Auto;
    OverflowWrap overflow_wrap = OverflowWrap::Normal;
    FontKerning font_kerning = FontKerning::Auto;
    // font-synthesis-* (css-fonts-4 §7.13–7.16): whether a face the family
    // lacks may be faked. Only bold and slant are ever synthesized here;
    // small caps and super- and subscript forms never are, so those two
    // are carried for the cascade and the computed value alone.
    bool font_synthesis_weight = true;
    FontSynthesisStyle font_synthesis_style = FontSynthesisStyle::Auto;
    bool font_synthesis_small_caps = true;
    bool font_synthesis_position = true;
    // font-feature-settings (css-fonts-4 §6.12): the tags de-duplicated,
    // the last setting of each kept, in ascending order; null for normal.
    // Inherited.
    std::shared_ptr<std::vector<FontFeature> const> font_feature_settings;
    // font-variation-settings (css-fonts-4 §8.2), in tag order; null for
    // normal. The lines a variable font asks for follow it; its outlines
    // are drawn at the font's default instance.
    std::shared_ptr<std::vector<text::AxisSetting> const> font_variation_settings;
    // font-variant and its longhands (css-fonts-4 §6.4 to §6.11).
    // Inherited.
    FontVariant font_variant;
    // font-language-override (css-fonts-4 §6.13): the OpenType language
    // system tag the fonts are shaped with instead of the one the
    // element's language maps to, its trailing spaces dropped; empty for
    // normal. Inherited.
    std::string font_language_override;
    // The element's language (HTML §3.2.6.2): its xml:lang or lang
    // attribute, or its parent's language when it has neither; what a
    // font's language system (`locl` forms) is chosen by. Empty when
    // nothing says. Not a property: handed down the tree.
    std::string language;
    // Whether it is the two-letter language `tag`, of whatever region.
    bool language_is(std::string_view tag) const
    {
        return language.size() >= 2 && (language[0] | 0x20) == tag[0] && (language[1] | 0x20) == tag[1]
            && (language.size() == 2 || language[2] == '-');
    }
    TextTransform text_transform = TextTransform::None;
    // css-text-decor-4 §7: the shadows the text casts (inherited); null for
    // none.
    std::shared_ptr<Shadows const> text_shadow;
    ListStyleType list_style_type; // disc
    ListStylePosition list_style_position = ListStylePosition::Outside;
    // list-style-image (css-lists-3 §3.1): the picture a list item's marker
    // is, in place of its list-style-type while the picture can be shown.
    // Inherited; none without one.
    std::optional<BackgroundImage> list_style_image;
    // What this list item's marker counts to: the `list-item` counter as it
    // stood once this box had its turn (css-lists-3 §4.2 increments it by one
    // on every `display: list-item` box). Meaningless on anything else.
    CounterValue list_item_value = 0;
    // css-text-decor-4: the decoration this box declares (line, style,
    // color, thickness: not inherited) and how the lines it and its
    // ancestors draw sit on its own text (offset, position, skip-ink:
    // inherited). `decorations` is what the box's ancestors propagate to
    // it (§2.1), settled after the cascade; its own text draws those and
    // then its own.
    std::uint8_t text_decoration_line = 0;
    DecorationStyle text_decoration_style = DecorationStyle::Solid;
    Color text_decoration_color;
    bool text_decoration_current_color = true;
    DecorationLength text_decoration_thickness;
    DecorationLength text_underline_offset;
    std::uint8_t text_underline_position = 0;
    SkipInk text_decoration_skip_ink = SkipInk::Auto;
    // text-decoration-skip-spaces (SkipSpaces bits; `start end` at first,
    // inherited) and text-decoration-inset (null for 0).
    std::uint8_t text_decoration_skip_spaces = SkipSpaces::Start | SkipSpaces::End;
    std::shared_ptr<DecorationInset const> text_decoration_inset;
    // The emphasis marks beside the text, all inherited: which (null for
    // none), their color (none for currentcolor), and their side of the line
    // (EmphasisPosition bits).
    std::shared_ptr<EmphasisMark const> text_emphasis;
    std::optional<Color> text_emphasis_color;
    std::uint8_t text_emphasis_position = 0;
    // The part a box plays in a ruby (css-ruby-1 §2), beside its display:
    // `inline` for all of them, and `block` for a block ruby.
    RubyRole ruby_role = RubyRole::None;
    RubyAlign ruby_align = RubyAlign::SpaceAround;
    RubyMerge ruby_merge = RubyMerge::Separate;
    RubyOverhang ruby_overhang = RubyOverhang::Auto;
    RubyPosition ruby_position = RubyPosition::Alternate;
    std::shared_ptr<std::vector<Decoration> const> decorations;
    // Whether this is an inline box that it or an inline box around it
    // moves off its parent's baseline (vertical-align other than baseline):
    // where its decorations are drawn. Settled after the cascade.
    bool raised_inline = false;
    // The decoration this box declares, as it reaches its own text and its
    // in-flow children's: none when it declares no line (blink alone is
    // none, never being drawn).
    std::optional<Decoration> own_decoration() const
    {
        std::uint8_t const lines = text_decoration_line & ~DecorationLine::Blink;
        // A display: contents element has no box to decorate with: its
        // ancestors' lines pass through it, its own reach nothing.
        if (lines == 0 || display == Display::Contents)
            return std::nullopt;
        Decoration own;
        own.on_line_baseline = display != Display::Inline || !raised_inline;
        own.of_block = display != Display::Inline;
        own.font_size = font_size;
        if (lines & (DecorationLine::SpellingError | DecorationLine::GrammarError)) {
            // An error's mark is the engine's: neither its color nor its
            // style, thickness or place is the page's to say.
            own.lines = DecorationLine::Underline;
            own.style = DecorationStyle::Wavy;
            own.color = (lines & DecorationLine::SpellingError) ? Color::rgb(220, 0, 0) : Color::rgb(0, 128, 0);
            return own;
        }
        own.lines = lines;
        own.style = text_decoration_style;
        // currentColor is here what the text is drawn in: its outline's
        // color where it has one that shows, else its fill's, as Chrome's.
        own.color = !text_decoration_current_color                     ? text_decoration_color
            : text_stroke_width > 0 && text_stroke_ink().a != 0 ? text_stroke_ink()
                                                                : text_ink();
        own.thickness = text_decoration_thickness;
        own.offset = text_underline_offset;
        own.position = text_underline_position;
        if (text_decoration_inset) {
            own.inset = *text_decoration_inset;
            own.cloned = box_decoration_clone;
            own.rtl = direction == Direction::Rtl;
        }
        // Down a page the underline is on the left of the text, and on the
        // right in Japanese, Korean and Mongolian (§2.6, `auto`).
        if ((writing_mode == WritingMode::VerticalRl || writing_mode == WritingMode::VerticalLr)
            && !(own.position & (UnderlinePosition::Left | UnderlinePosition::Right)) && (language_is("ja") || language_is("ko") || language_is("mn")))
            own.position |= UnderlinePosition::Right;
        return own;
    }
    // Every decoration this box's text wears: those its ancestors propagate
    // to it (§2.1), outermost first, then its own.
    std::vector<Decoration> all_decorations() const
    {
        std::vector<Decoration> out;
        if (decorations)
            out = *decorations;
        if (std::optional<Decoration> const own = own_decoration())
            out.push_back(*own);
        return out;
    }
    // The spacing properties, all inherited: extra room after each character
    // and after each word separator (`normal` is none of either), and how far
    // the first line of a block starts in — a percentage of the containing
    // block's width, resolved at layout.
    float letter_spacing = 0;
    float word_spacing = 0;
    LengthPercent text_indent = LengthPercent::px(0);

    // Generated content: what a ::before or ::after box shows (meaningful
    // on those boxes' styles), the quotation marks in force (inherited),
    // and — on an element's own style — its generated boxes, when it has any.
    Content content;
    std::shared_ptr<QuotePairs const> quotes;
    std::shared_ptr<GeneratedContent const> generated;
    // The counter operations this box performs, in the order they were
    // written; null is none. A reset makes an instance of its own, an
    // increment adds to the innermost instance in scope, a set writes it.
    // Shared, because most boxes name no counter at all.
    std::shared_ptr<CounterOps const> counter_reset;
    std::shared_ptr<CounterOps const> counter_increment;
    std::shared_ptr<CounterOps const> counter_set;
    // What ::first-letter asks for, when a rule addresses it: the style the
    // first letter of this block's first line wears, cascaded from the
    // element. Null when nothing addresses it.
    std::shared_ptr<ComputedStyle const> first_letter;
    // ::first-line (css-pseudo-4 §2.3): the style the block's first formatted
    // line wears, cascaded from this element's ::first-line rules (or handed
    // down to the block box that holds that line), null for none.
    std::shared_ptr<ComputedStyle const> first_line;
    // What ::placeholder asks for, on a field: the style of the text it shows
    // while it holds none, cascaded from the field. Null when nothing
    // addresses it.
    std::shared_ptr<ComputedStyle const> placeholder;
    // The same for the pieces of a control that have pseudo-elements of
    // their own (ControlPart in Selector.h): what its moving part goes over
    // (a slider's track, a progress bar's whole bar), and that part or button
    // (the thumb, the value, a file input's button).
    std::shared_ptr<ComputedStyle const> control_track;
    std::shared_ptr<ComputedStyle const> control_fill;
    // The custom properties in force (--name → its component values, as
    // written, var() references already substituted): inherited, shared
    // with the parent until an element declares one of its own.
    std::shared_ptr<CustomProperties const> custom;
    // The animation-* and transition-* properties (css/Animation.h), null
    // while every one of them is at its initial value. Not inherited.
    std::shared_ptr<AnimationLists const> animation;
    std::shared_ptr<TransitionLists const> transition;
    // Whether this box, or one it is in, is display: none: which ends its
    // CSS animations and transitions (css-animations-1 §3).
    bool undisplayed = false;
    // Whether a property that does not inherit took its parent's value all
    // the same (`inherit`, or `all: inherit`): such a style reads more of
    // its parent than inheritance carries, so a restyle that recomputes the
    // parent recomputes it too.
    bool inherits_explicitly = false;
    // The element's classes, id and attributes, as written, that the rules
    // test on an element other than the one they style (an ancestor, an
    // earlier sibling); null when it has none. A restyle compares them before
    // and after an element's own change to learn which others it reaches.
    std::shared_ptr<std::vector<std::string> const> selector_features;

    // SVG's painting properties (SVG 2 §13), all inherited but the two
    // gradient-stop ones. They apply to the shapes inside an <svg> and
    // are read by the SVG renderer; on an HTML box they do nothing.
    SvgPaint fill;
    SvgPaint stroke = SvgPaint::none();
    float fill_opacity = 1;
    float stroke_opacity = 1;
    LengthPercent stroke_width = LengthPercent::px(1);
    FillRule fill_rule = FillRule::NonZero;
    StrokeLineCap stroke_linecap = StrokeLineCap::Butt;
    StrokeLineJoin stroke_linejoin = StrokeLineJoin::Miter;
    float stroke_miterlimit = 4;
    std::shared_ptr<std::vector<float> const> stroke_dasharray; // null: solid
    float stroke_dashoffset = 0;
    Color stop_color = Color::rgb(0, 0, 0); // not inherited
    float stop_opacity = 1; // not inherited
    // The rest of SVG's inherited properties: what the renderer is told
    // about quality, how text is anchored, the order a shape's parts are
    // painted in, and the markers on its vertices.
    FillRule clip_rule = FillRule::NonZero;
    SvgColorSpace color_interpolation = SvgColorSpace::Srgb;
    SvgColorSpace color_interpolation_filters = SvgColorSpace::LinearRgb;
    ShapeRendering shape_rendering = ShapeRendering::Auto;
    TextRendering text_rendering = TextRendering::Auto;
    TextAnchor text_anchor = TextAnchor::Start;
    PaintOrder paint_order = PaintOrder::Normal;
    MarkerReference marker_start;
    MarkerReference marker_mid;
    MarkerReference marker_end;
    // And those that are not inherited; null while all are initial.
    std::shared_ptr<SvgGeometry const> svg;
    // What they come to, for a reader: the element's own or the initial ones.
    SvgGeometry const& svg_geometry() const
    {
        static SvgGeometry const initial;
        return svg ? *svg : initial;
    }

    bool bold() const { return font_weight >= 600; }
    bool slanted() const { return font_style != FontStyle::Normal; }
    // The weight and slant glyphs are drawn with: what the text asks for,
    // less what font-synthesis forbids faking in a face that lacks it. A
    // face that designs every style itself has nothing to fake.
    bool drawn_bold(bool designed) const { return bold() && (designed || font_synthesis_weight); }
    bool drawn_slant(bool designed) const
    {
        if (designed)
            return slanted();
        switch (font_synthesis_style) {
        case FontSynthesisStyle::Auto: return slanted();
        case FontSynthesisStyle::None: return false;
        case FontSynthesisStyle::ObliqueOnly: return font_style == FontStyle::Oblique;
        }
        return false;
    }
    float line_height_px() const
    {
        switch (line_height.kind) {
        case LineHeight::Kind::Normal: return font_size * 1.2f;
        case LineHeight::Kind::Number: return font_size * line_height.value;
        case LineHeight::Kind::Px: return line_height.value;
        }
        return font_size * 1.2f;
    }
};

// A ::before or ::after box: its computed style (inheriting from the
// originating element) and the text it shows, resolved in tree order —
// attributes read, quotation marks chosen by the nesting depth.
struct GeneratedBox {
    ComputedStyle style;
    std::string text; // UTF-8
    std::optional<std::string> alt; // the content's alternative text, resolved as `text` is
};

struct GeneratedContent {
    std::optional<GeneratedBox> before;
    std::optional<GeneratedBox> after;
    // ::marker, for a list item that rules style it (css-lists-3 §3.1):
    // the marker's own style, and its text when `content` gives one — with
    // `normal` the list style writes the marker, with `none` there is none.
    std::optional<GeneratedBox> marker;
    // ::backdrop, for an element of the top layer: the box behind it.
    std::optional<GeneratedBox> backdrop;
};


// Changes what a style's transform is made of; a style whose every part is
// back at its initial value holds none again.
template<typename Change>
void edit_transforms(ComputedStyle& style, Change&& change)
{
    Transforms next = style.transforms ? *style.transforms : Transforms {};
    change(next);
    if (next == Transforms {})
        style.transforms = nullptr;
    else
        style.transforms = std::make_shared<Transforms const>(std::move(next));
}
}
