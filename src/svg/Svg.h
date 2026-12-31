#pragma once

// The SVG subset: an <svg> element's content — paths, the basic shapes,
// groups, nested viewports, <use>, gradients, clip paths, a first cut of
// text — drawn into a bitmap through our own rasterizer, styled by the
// computed styles the cascade gave its elements, presentation attributes
// included. Inline in an HTML page it is a replaced element laid out and
// painted as a picture of the box's size; as a file it decodes like any
// other image, at its own intrinsic size.

#include "core/Bitmap.h"
#include "css/StyleResolver.h"
#include "paint/FilterGraph.h"
#include "svg/Raster.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::dom {
class Document;
class Element;
}

namespace sashfold::svg {

// What an <svg> says about its own size: a width and a height when they
// are written as absolute lengths (a percentage is not a size of its
// own), and the ratio its viewBox gives, width over height.
struct IntrinsicSize {
    std::optional<float> width;
    std::optional<float> height;
    std::optional<float> ratio;
};
IntrinsicSize intrinsic_size(dom::Element const& svg);

// The picture an <image> element names, as whoever fetches the page's
// pictures has it: null while it has not come, or could not be had. The
// renderer fetches nothing itself; a `data:` picture it decodes on its own.
using Pictures = std::function<std::shared_ptr<Bitmap const>(dom::Element const& image)>;

// Pixels a drawing has past its viewport on each side.
struct Overhang {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    bool any() const { return left > 0 || top > 0 || right > 0 || bottom > 0; }
};

// Draws the element's content into a transparent bitmap of the given size,
// and as much more on each side as `over` says,
// in CSS px, the viewBox fitted to it as preserveAspectRatio says.
// `pictures` answers for the <image> elements that name a resource.
Bitmap render(dom::Element const& svg, css::StyleMap const& styles, float width, float height,
    Pictures const* pictures = nullptr, Overhang const& over = {});

// A standalone SVG document's bytes, decoded at the size it declares — the
// viewBox's when it declares none, 300 by 150 when it has neither — and
// held to `max_pixels`. With `scale` given, a small picture is drawn
// larger — as many times its size as makes its shorter side at least 128
// px, up to four — and the factor is written there, so that a page
// showing the picture bigger than its declared size has the extra detail
// a vector picture owes it: the caller reports that factor as the
// picture's density.
bool looks_like_svg(std::vector<std::uint8_t> const& bytes);
// `fragment`, when the picture's URL ends in one, names a <view> element
// whose viewBox frames the picture instead of the root's (SVG 2 §8.3).
std::optional<Bitmap> decode_svg(std::vector<std::uint8_t> const& bytes, std::size_t max_pixels = 16u << 20,
    float* scale = nullptr, std::string_view fragment = {});

// --- Geometry for script (SVG 2 §5.13, §8.4, §9.2) -------------------------
//
// What getBBox, getCTM, getScreenCTM and the SVGGeometryElement methods ask,
// worked out by the walk render() draws by: the same transforms, viewBox
// fitting and shape geometry, at the size the outermost <svg> is laid out at.

// The computed style of an element, from whoever holds the styles.
using StyleOf = std::function<css::ComputedStyle const*(dom::Element const&)>;

// A filter list as the steps it is drawn by, the SVG filters it refers to
// found in `document` (null for none) and their styles by `style_of`. Boxes
// are fractions of `bounds`, percentages are of the viewport, and user space
// goes to pixels by `to_pixels`. A list naming no filter that is there is
// empty; nullopt for one in error, which draws nothing.
struct FilterPlace {
    Box bounds;
    Matrix to_pixels;
    float viewport_width = 0;
    float viewport_height = 0;
};
std::optional<paint::FilterGraph> filter_graph(css::FilterList const& filters, Color current, FilterPlace const& place, dom::Document const* document,
    StyleOf const& style_of);

// An element's user space: the matrix from it (its own transform applied,
// and for an <svg> its viewBox) to the outermost <svg>'s box in CSS px, and
// the viewport a percentage in it is of.
struct UserSpace {
    Matrix ctm;
    float viewport_width = 0;
    float viewport_height = 0;
};

// Conditional processing (SVG 2 §5.9): whether an element's
// requiredExtensions and systemLanguage attributes let it be rendered. An
// element that fails is not rendered, and nothing in it is; a <switch>
// renders the first of its children that passes, which `switch_choice`
// names (null when none does).
bool conditions_pass(dom::Element const& element);
dom::Element const* switch_choice(dom::Element const& switch_element);

// The outermost <svg> of the SVG fragment an element is in (the element
// itself when it is one with no <svg> above it), or null.
dom::Element const* outermost_svg(dom::Element const& element);

// The element's user space inside `root` drawn at width × height; nullopt when
// the element is not inside root or is not rendered (display: none).
std::optional<UserSpace> user_space(dom::Element const& root, dom::Element const& element, float width, float height, StyleOf const& style_of);

// A basic shape's or a path's geometry in its user space; nullopt for any
// other element.
std::optional<Path> geometry_of(dom::Element const& element, UserSpace const& space, StyleOf const& style_of);

// getBBox (§5.13.1): the tight bounds of the fill geometry in the element's
// user space — a container's the union of its children's, each through its
// own transform; an empty box at the origin for nothing.
// `options` are SVG 2 §4.8.3's SVGBoundingBoxOptions: what the box counts.
// (The markers are not counted yet.)
struct BoxOptions {
    bool fill = true;
    bool stroke = false;
    bool markers = false;
    bool clipped = false;
};
Box bounding_box(dom::Element const& element, UserSpace const& space, StyleOf const& style_of, BoxOptions const& options = {});
// Whether the element is one that is never rendered (a <defs>, a <clipPath>,
// a <symbol>) or is inside one: it draws nothing where it stands.
bool in_never_rendered(dom::Element const& element);

// The length of a path and the point a distance along it (§9.4), measured
// on the path flattened finely; and whether a point is in its fill or
// within half a stroke width of it.
float path_length(Path const& path);
Point point_at_length(Path const& path, float distance);
bool point_in_fill(Path const& path, Point point, bool even_odd);
bool point_in_stroke(Path const& path, Point point, float stroke_width);

// A text content element's advance in user units (getComputedTextLength).
float text_length(dom::Element const& element, StyleOf const& style_of);

// The element a point hits inside an <svg> drawn at width × height (SVG 2
// §15.6): the last in paint order whose fill or stroke the point falls in —
// a shape, a text's box, an image's rectangle; a <use> answers for what it
// draws. Hidden elements and pointer-events: none pass the point through.
// Null when nothing inside is hit (the <svg> itself answers then).
dom::Element const* element_at(dom::Element const& root, float width, float height, Point point, StyleOf const& style_of);

// The microsyntaxes, for the tests: path data (§9.3) and a transform
// list (§8.5). An error in path data keeps what came before it, as the
// specification asks.
Path parse_path_data(std::string_view data);
// Whether path data is whole: a moveto first, each command with the
// numbers it takes, nothing left over — what CSS's path() asks of its string.
bool path_data_valid(std::string_view data);
// Path data in its canonical spelling, as the `d` property says it back
// (SVG 2 §9.3.2, css-shapes-1 §3.1.3): each command's letter as written,
// one command per segment, its numbers after it, single spaces between
// ("M 0 0 L 1 1 Z"). Empty for no data; nullopt when the data is not whole.
std::optional<std::string> canonical_path_data(std::string_view data);
// Path data as its segments (SVG 2 §9.3, the SVG Paths module's path
// segments): one per command, a command's further sets of numbers each a
// segment of their own (after a moveto, linetos), the letters as written.
// An arc's two flags are 0 or 1 among its seven values.
struct PathSegment {
    char command = 'M';
    std::array<float, 7> values {};
    bool operator==(PathSegment const&) const = default;
};
// How many numbers a command's letter takes; -1 for a letter that is none.
int path_command_arity(char command);
// The segments read up to the first error; `whole` says whether there was
// none (an empty string is whole).
std::vector<PathSegment> path_segments(std::string_view data, bool* whole = nullptr);
std::string path_segments_text(std::span<PathSegment const> segments);
Matrix parse_transform(std::string_view text);
// A polyline's or polygon's points (SVG 2 §10.5): coordinates in pairs,
// with spaces or one comma between any two. A last coordinate without its
// pair is dropped; anything that is not a number where one belongs leaves
// no points at all.
std::vector<Point> parse_points(std::string_view text);
std::vector<std::pair<double, double>> parse_point_pairs(std::string_view text); // the same, as written

}
