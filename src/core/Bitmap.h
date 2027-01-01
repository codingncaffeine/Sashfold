#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace sashfold {

struct Color {
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    std::uint8_t a = 255;

    // (core/Wire.h)
    template<typename Wire> constexpr void fields(Wire& wire) { wire(r, g, b, a); }

    static constexpr Color rgb(std::uint8_t red, std::uint8_t green, std::uint8_t blue)
    {
        return Color { red, green, blue, 255 };
    }

    static constexpr Color rgba(std::uint8_t red, std::uint8_t green, std::uint8_t blue, std::uint8_t alpha)
    {
        return Color { red, green, blue, alpha };
    }

    friend constexpr bool operator==(Color const&, Color const&) = default;
};

struct Rect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;

    constexpr int right() const { return x + width; }
    constexpr int bottom() const { return y + height; }
    constexpr bool is_empty() const { return width <= 0 || height <= 0; }
    constexpr bool contains(int px, int py) const
    {
        return px >= x && py >= y && px < right() && py < bottom();
    }
    // (core/Wire.h)
    template<typename Wire> constexpr void fields(Wire& wire) { wire(x, y, width, height); }
    friend constexpr bool operator==(Rect const&, Rect const&) = default;
};

// A rectangle whose four corners are quarter ellipses — the shape
// border-radius describes. Every corner keeps two radii: one measured
// along the horizontal edge it touches, one along the vertical. All
// eight zero and the shape is its rectangle.
//
// The curves come out of a square root of an exactly-rounded quotient,
// so the same pixels are drawn on every machine.
struct RoundedRect {
    float x = 0;
    float y = 0;
    float width = 0;
    float height = 0;
    float top_left_x = 0;
    float top_left_y = 0;
    float top_right_x = 0;
    float top_right_y = 0;
    float bottom_right_x = 0;
    float bottom_right_y = 0;
    float bottom_left_x = 0;
    float bottom_left_y = 0;

    static RoundedRect of(Rect const& rect);

    // The whole pixels the shape can touch.
    Rect bounds() const;
    bool is_empty() const { return width <= 0 || height <= 0; }
    bool is_rectangular() const;

    // CSS Backgrounds §5.2: when the two radii along one edge together
    // overrun it, every radius shrinks by the same factor.
    void settle();

    // Where the shape's left and right edges lie at a height; false when
    // that height is outside it, or the two edges have met.
    bool span_at(float sample_y, float& left, float& right) const;

    // Whether a point lies inside the shape.
    bool contains_point(float px, float py) const;

    // How much of the pixel whose top-left corner is (px, py) the shape
    // covers, from 0 (none) through 255 (all of it).
    std::uint8_t coverage(int px, int py) const;

    // The shape a border of these widths leaves inside itself: each
    // radius loses the border behind it and stops at zero (§5.2).
    RoundedRect inset(float left, float top, float right, float bottom) const;
};

class VectorSource;

// A picture's bytes as they lie, whoever keeps them.
class PixelView : public std::span<std::uint8_t const> {
public:
    using std::span<std::uint8_t const>::span;
    friend bool operator==(PixelView a, PixelView b)
    {
        return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
    }
};

// Memory a picture's pixels may lie in that is not the picture's own: a
// block two processes share (platform/SharedMemory.h). The picture holds it
// for as long as it lives.
class PixelBlock {
public:
    PixelBlock() = default;
    PixelBlock(PixelBlock const&) = delete;
    PixelBlock& operator=(PixelBlock const&) = delete;
    virtual ~PixelBlock() = default;
    virtual std::span<std::uint8_t> bytes() = 0;
};

// Where a Bitmap keeps its pixels: in memory of its own, or in a block. A
// copy is always in memory of its own, so that what is drawn on it is seen
// by nobody else.
class PixelStore {
public:
    PixelStore() = default;
    explicit PixelStore(std::vector<std::uint8_t> own)
        : m_own(std::move(own))
        , m_at(m_own.data())
        , m_size(m_own.size())
    {
    }
    // The first `size` bytes of the block, which has them.
    PixelStore(std::shared_ptr<PixelBlock> block, std::size_t size)
        : m_block(std::move(block))
        , m_at(m_block->bytes().data())
        , m_size(size)
    {
    }
    PixelStore(PixelStore const& other)
        : PixelStore(other.m_size ? std::vector<std::uint8_t>(other.m_at, other.m_at + other.m_size) : std::vector<std::uint8_t>())
    {
    }
    PixelStore(PixelStore&& other) noexcept { swap(other); }
    PixelStore& operator=(PixelStore const& other)
    {
        if (this == &other)
            return *this;
        if (!m_block && !other.m_block) {
            m_own = other.m_own; // (in the room it has, when that will do)
            m_at = m_own.data();
            m_size = m_own.size();
            return *this;
        }
        PixelStore copy(other);
        swap(copy);
        return *this;
    }
    PixelStore& operator=(PixelStore&& other) noexcept
    {
        PixelStore taken(std::move(other));
        swap(taken);
        return *this;
    }
    ~PixelStore() = default;

    void swap(PixelStore& other) noexcept
    {
        m_own.swap(other.m_own);
        m_block.swap(other.m_block);
        std::swap(m_at, other.m_at);
        std::swap(m_size, other.m_size);
    }

    std::uint8_t* data() { return m_at; }
    std::uint8_t const* data() const { return m_at; }
    std::size_t size() const { return m_size; }
    std::uint8_t& operator[](std::size_t at) { return m_at[at]; }
    std::uint8_t operator[](std::size_t at) const { return m_at[at]; }
    std::shared_ptr<PixelBlock> const& block() const { return m_block; }
    // The bytes as a vector: its own given away, or a copy of a block's.
    // The store is then empty.
    std::vector<std::uint8_t> take()
    {
        PixelStore taken;
        swap(taken);
        if (taken.m_block)
            return std::vector<std::uint8_t>(taken.m_at, taken.m_at + taken.m_size);
        return std::move(taken.m_own);
    }

private:
    std::vector<std::uint8_t> m_own;
    std::shared_ptr<PixelBlock> m_block;
    std::uint8_t* m_at = nullptr;
    std::size_t m_size = 0;
};

// An RGBA8 image, row-major, no padding between rows.
class Bitmap {
public:
    Bitmap(int width, int height, Color fill = Color::rgb(255, 255, 255));
    // A picture made elsewhere, taken as it is: `pixels` is width * height
    // * 4 bytes (made so when it is not), and nothing is copied.
    Bitmap(int width, int height, std::vector<std::uint8_t> pixels);
    // A picture that lies in `block`, which has width * height * 4 bytes or
    // more, as they stand: what is drawn on it is drawn there. In memory of
    // its own, and transparent, when the block is none or too small.
    Bitmap(int width, int height, std::shared_ptr<PixelBlock> block);

    // What the picture says of its own size (css-images-3 §5.1), for the
    // CSS sizing of a background or a mask: a vector picture may have no
    // width or height of its own, or not even a ratio, and is then drawn
    // at a size of its decoder's choosing. `density` is its pixels per CSS
    // px: above one for a vector picture drawn larger, for detail.
    struct NaturalSize {
        bool width = true;
        bool height = true;
        bool ratio = true;
        float density = 1;
        // A vector picture's source, which draws it again at any size so
        // that a picture shown larger than it was decoded stays sharp;
        // null for a raster picture.
        std::shared_ptr<VectorSource const> vector;
        // The Exif orientation its decoder turned it by (core/Exif.h): 1
        // when the pixels are as they were stored.
        std::uint8_t orientation = 1;
        // The resolution the file gives for itself, in pixels per CSS px
        // (a PNG's pHYs, a JPEG's JFIF density); 0 when it gives none.
        float resolution = 0;
        // A frame of a picture that moves, and some of its frames let
        // through what is under them.
        bool see_through = false;
    };
    NaturalSize natural;
    // The same picture in Display P3, when its file's profile holds colors
    // sRGB cannot: these pixels stay sRGB, which is what a page is painted
    // in, and a canvas that holds Display P3 draws from this one.
    std::shared_ptr<Bitmap const> wide;
    // The picture's samples as its file stored them, when a profile changed
    // them on the way to these pixels: what is drawn where a profile is to
    // be left unread (createImageBitmap's colorSpaceConversion: "none").
    std::shared_ptr<Bitmap const> unconverted;

    int width() const { return m_width; }
    int height() const { return m_height; }
    PixelView pixels() const { return PixelView(m_pixels.data(), m_pixels.size()); }
    // For a writer that fills the whole picture at once (a video frame
    // converted into it).
    std::span<std::uint8_t> writable_pixels() { return { m_pixels.data(), m_pixels.size() }; }
    // Another picture's pixels, of this size, in place of these; what these
    // were comes back in `pixels`.
    void swap_pixels(std::vector<std::uint8_t>& pixels);
    // Its pixels given away, when nobody will look at the picture again.
    std::vector<std::uint8_t> take_pixels() { return m_pixels.take(); }
    // The block the pixels lie in; null when they are the picture's own.
    std::shared_ptr<PixelBlock> const& block() const { return m_pixels.block(); }

    bool contains(int x, int y) const
    {
        return x >= 0 && y >= 0 && x < m_width && y < m_height;
    }

    Color pixel(int x, int y) const;

    // Overwrites the destination outright.
    void set_pixel(int x, int y, Color color);

    // Source-over compositing against the existing destination pixel.
    void blend_pixel(int x, int y, Color color);

    // blend_pixel for a run of pixels along a row, the first at (x, y):
    // what each call would have written, without each call's tests.
    void blend_row(int x, int y, std::span<Color const> colors);

    // Lays a color over a pixel by a rule of its own (a blend mode): the
    // clips fade the color as they do any other, then `mixed(under, color)`
    // is what the pixel becomes.
    template<typename Mix>
    void mix_pixel(int x, int y, Color color, Mix&& mixed)
    {
        if (!writable(x, y))
            return;
        if (!m_round_clips.empty())
            color.a = static_cast<std::uint8_t>((static_cast<unsigned>(color.a) * round_clip_coverage(x, y) + 127u) / 255u);
        if (color.a != 0)
            write_raw(x, y, mixed(pixel(x, y), color));
    }

    void fill_rect(Rect rect, Color color);

    // Opens the rectangle to whatever is shown BEHIND this bitmap: a pixel
    // wholly inside it becomes transparent black, and one a rounded clip
    // covers in part keeps its colour and that much less of its alpha.
    // What is painted over the rectangle afterwards composites as onto any
    // pixel, so it lies over what shows through. It is how a picture
    // someone else shows — a video's frame, put there by a compositor —
    // has its place kept in a page's painting.
    void punch(Rect rect);
    // The same through a shape: `coverage` says how much of each of the
    // rectangle's pixels it takes, a row after another.
    void punch(Rect rect, std::vector<std::uint8_t> const& coverage);

    // A filled rectangle whose corners are quarter circles of the given
    // radius — integer geometry only, so it is byte-identical everywhere.
    void fill_round_rect(Rect rect, int radius, Color color);

    // The shape `fill_round_rect` fills, as rectangles from the top down —
    // a row each through the corners, the rows between them as one: what is
    // drawn clipped to each in turn lands on exactly the pixels the fill
    // takes.
    static std::vector<Rect> round_rect_bands(Rect rect, int radius);

    // A box with a border: `fill_round_rect`'s shape in `border`, and
    // inside it, `border_width` in from every edge, the same shape in
    // `fill` — the border only where the inside is not, so that each
    // composites over what lies under the box and never over the other. A
    // translucent inside shows what is behind the box, not its border's
    // color. With opaque colors it is the two fills, one over the other.
    void fill_round_box(Rect rect, int radius, int border_width, Color border, Color fill);

    // A filled shape with rounded corners, the curves antialiased; the
    // straight parts are filled as `fill_rect` would fill them.
    void fill_rounded(RoundedRect const& shape, Color color);

    // Fills what lies inside `outer` but outside `inner`, asking `color_at`
    // for the color of each pixel's center — the ring a border draws.
    void fill_ring(RoundedRect const& outer, RoundedRect const& inner,
        std::function<bool(float, float, Color&)> const& color_at);

    // Copies the source's pixels over this bitmap at (x, y), clipped; no
    // blending — the source replaces what was there.
    void blit(Bitmap const& source, int x, int y);

    // Composites the source over this bitmap at (x, y), pixel for pixel,
    // source-over and clipped as any other write is: what `blit` is for a
    // picture with transparency in it, which must let through what it is
    // laid on.
    void draw(Bitmap const& source, int x, int y);

    // Moves every pixel of this bitmap `alpha` of the way towards the
    // source's, the source placed at (x, y) and clipped as any other write
    // is. It is how a group is composited at its own opacity: the group is
    // painted onto a copy of the backdrop it stands on, and each pixel is
    // then moved that far from the backdrop towards the result. For
    // content that composites only source-over — all of ours — that is
    // exactly the group's colour at that alpha, and it needs no
    // premultiplied surface to reach it: a pixel the group never touched
    // moves between two equal values and does not change at all.
    void blend_over(Bitmap const& source, int x, int y, float alpha);

    // Draws the source scaled into `dest` with source-over compositing:
    // box-filtered when shrinking, nearest when growing, in integer
    // arithmetic, averaging premultiplied so transparent edges do not fringe.
    void draw_scaled(Bitmap const& source, Rect dest);

    // Draws an opaque picture — a video's frame — scaled into `dest` with
    // bilinear filtering, as browsers draw video: each pixel from the four
    // source pixels around its centre. The source's alpha is not read. Whole
    // rows are written straight into the store; only the pixels a rounded
    // clip's curve crosses go through the blend.
    void draw_scaled_opaque(Bitmap const& source, Rect dest);

    // Draws the source as a plane turned, scaled or seen in perspective:
    // `to_target` takes a point of the source, in its own pixels, to where
    // it lands here (three rows of three, the third dividing the first
    // two). Each pixel here is read from the four source pixels around the
    // point it comes from, premultiplied, with nothing but transparency
    // past the source's edges — so the plane's edges are smooth — and laid
    // over what is here at `opacity`. What would land behind the viewer is
    // not drawn. With `solid_edges` the pixels on the source's edges run on
    // a little way past them in place of the transparency, for a source whose
    // shape is cut by what is laid over it: however much it is enlarged, it
    // does not fade towards its edges.
    void draw_transformed(Bitmap const& source, std::array<double, 9> const& to_target, float opacity, bool solid_edges = false);

    // A clip rectangle every write honors (pixels outside it stay as they
    // are); none by default. The painter narrows it for a box that clips
    // its overflow and restores it after.
    void set_clip(std::optional<Rect> clip) { m_clip = clip; }
    std::optional<Rect> const& clip() const { return m_clip; }

    // Rounded clips, innermost last: a write is faded by how much of its
    // pixel every shape on the stack covers, so a curve clips a curve.
    // The painter pushes one for a box that rounds its corners and clips
    // what it holds, and truncates back to the depth it saved.
    std::size_t round_clip_depth() const { return m_round_clips.size(); }
    void push_round_clip(RoundedRect const& shape) { m_round_clips.push_back(shape); }
    void truncate_round_clips(std::size_t depth)
    {
        if (depth < m_round_clips.size())
            m_round_clips.resize(depth);
    }

    // Where this bitmap's corner stands in the plane its shapes are given
    // in: (0, 0) unless set. A bitmap that is a window onto a larger
    // picture — one item of a page drawn alone — sets it, and the shapes
    // with curves (fill_rounded, fill_ring, the rounded clips) are then
    // taken in the plane's own coordinates, so that their edges fall on
    // exactly the pixels they fall on in the whole picture. Everything
    // else is given in the bitmap's own pixels as ever.
    void set_origin(int x, int y)
    {
        m_origin_x = x;
        m_origin_y = y;
    }

private:
    bool writable(int x, int y) const
    {
        return contains(x, y) && (!m_clip || m_clip->contains(x, y));
    }

    // How much of the pixel the rounded clips leave writable, 0 to 255.
    std::uint8_t round_clip_coverage(int x, int y) const;

    // The store and the source-over blend, both past every clip test.
    void write_raw(int x, int y, Color color);
    void blend_raw(int x, int y, Color color);

    std::optional<Rect> m_clip;
    std::vector<RoundedRect> m_round_clips;
    std::size_t offset_of(int x, int y) const
    {
        return (static_cast<std::size_t>(y) * static_cast<std::size_t>(m_width)
                   + static_cast<std::size_t>(x))
            * 4u;
    }

    int m_width;
    int m_height;
    int m_origin_x = 0;
    int m_origin_y = 0;
    PixelStore m_pixels;
};

// What a vector picture is drawn from: the picture again at a size in
// pixels, drawn to fill it. Safe to ask from any thread; the last few sizes
// asked for are kept.
class VectorSource {
public:
    virtual ~VectorSource() = default;
    virtual std::shared_ptr<Bitmap const> at(int width, int height) const = 0;
    // The same for a picture with no size of its own shown in a box of
    // `box_width` by `box_height` CSS px, which is then the viewport its
    // percentages are of.
    virtual std::shared_ptr<Bitmap const> in_box(float box_width, float box_height, int width, int height) const = 0;
};

// An opaque picture scaled into `dest` with bilinear filtering, a row at a
// time, for whoever puts the rows somewhere itself: the columns from x0 up
// to x1, counted as dest is. What Bitmap::draw_scaled_opaque writes.
class SmoothRows {
public:
    SmoothRows(Bitmap const& source, Rect dest, int x0, int x1);
    // Row `y`, counted as dest is and within it: x1 - x0 pixels, four bytes
    // each, opaque.
    void row(int y, std::uint8_t* out);

private:
    struct Tap {
        std::uint32_t first;
        std::uint32_t second;
        std::uint32_t weight; // of the second, in 256ths
    };
    static Tap tap(int at, int dest_size, int source_size);

    Bitmap const& m_source;
    Rect m_dest;
    std::vector<Tap> m_columns; // where each column's two pixels begin in m_row
    std::uint32_t m_first = 0; // the source's columns that are read: from here,
    std::uint32_t m_count = 0; // so many
    std::vector<std::uint16_t> m_row;
};

}
