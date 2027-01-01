#include "core/Bitmap.h"

#include <algorithm>
#include <cstring>
#include <cmath>
#include <utility>

namespace sashfold {

Bitmap::Bitmap(int width, int height, Color fill)
    : m_width(std::max(width, 0))
    , m_height(std::max(height, 0))
{
    std::size_t const count = static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height);
    m_pixels = PixelStore(std::vector<std::uint8_t>(count * 4u));
    for (std::size_t i = 0; i < count; ++i) {
        m_pixels[i * 4u + 0u] = fill.r;
        m_pixels[i * 4u + 1u] = fill.g;
        m_pixels[i * 4u + 2u] = fill.b;
        m_pixels[i * 4u + 3u] = fill.a;
    }
}

Bitmap::Bitmap(int width, int height, std::vector<std::uint8_t> pixels)
    : m_width(std::max(width, 0))
    , m_height(std::max(height, 0))
{
    pixels.resize(static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height) * 4u);
    m_pixels = PixelStore(std::move(pixels));
}

Bitmap::Bitmap(int width, int height, std::shared_ptr<PixelBlock> block)
    : m_width(std::max(width, 0))
    , m_height(std::max(height, 0))
{
    std::size_t const size = static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height) * 4u;
    m_pixels = block && block->bytes().size() >= size ? PixelStore(std::move(block), size) : PixelStore(std::vector<std::uint8_t>(size));
}

void Bitmap::swap_pixels(std::vector<std::uint8_t>& pixels)
{
    pixels.resize(m_pixels.size());
    PixelStore other(std::move(pixels));
    m_pixels.swap(other);
    pixels = other.take();
}

Color Bitmap::pixel(int x, int y) const
{
    if (!contains(x, y))
        return Color::rgba(0, 0, 0, 0);
    std::size_t const at = offset_of(x, y);
    return Color { m_pixels[at + 0u], m_pixels[at + 1u], m_pixels[at + 2u], m_pixels[at + 3u] };
}

namespace {

// A color faded to the share of the pixel a clip leaves writable.
Color faded(Color color, unsigned coverage)
{
    color.a = static_cast<std::uint8_t>((static_cast<unsigned>(color.a) * coverage + 127u) / 255u);
    return color;
}

}

std::uint8_t Bitmap::round_clip_coverage(int x, int y) const
{
    unsigned coverage = 255;
    for (RoundedRect const& shape : m_round_clips) {
        unsigned const own = shape.coverage(x + m_origin_x, y + m_origin_y);
        if (own == 0)
            return 0;
        if (own == 255)
            continue;
        coverage = (coverage * own + 127u) / 255u;
        if (coverage == 0)
            return 0;
    }
    return static_cast<std::uint8_t>(coverage);
}

void Bitmap::write_raw(int x, int y, Color color)
{
    std::size_t const at = offset_of(x, y);
    m_pixels[at + 0u] = color.r;
    m_pixels[at + 1u] = color.g;
    m_pixels[at + 2u] = color.b;
    m_pixels[at + 3u] = color.a;
}

void Bitmap::set_pixel(int x, int y, Color color)
{
    if (!writable(x, y))
        return;
    if (!m_round_clips.empty()) {
        unsigned const coverage = round_clip_coverage(x, y);
        if (coverage == 0)
            return;
        if (coverage < 255) {
            blend_raw(x, y, faded(color, coverage));
            return;
        }
    }
    write_raw(x, y, color);
}

void Bitmap::blend_pixel(int x, int y, Color color)
{
    if (!writable(x, y))
        return;
    if (color.a == 0)
        return;
    if (!m_round_clips.empty()) {
        unsigned const coverage = round_clip_coverage(x, y);
        if (coverage == 0)
            return;
        color = faded(color, coverage);
    }
    blend_raw(x, y, color);
}

void Bitmap::blend_row(int x, int y, std::span<Color const> colors)
{
    if (y < 0 || y >= m_height || colors.empty())
        return;
    int from = std::max(x, 0);
    int to = std::min(x + static_cast<int>(colors.size()), m_width);
    if (m_clip) {
        if (y < m_clip->y || y >= m_clip->bottom())
            return;
        from = std::max(from, m_clip->x);
        to = std::min(to, m_clip->right());
    }
    if (!m_round_clips.empty()) {
        for (int at = from; at < to; ++at)
            blend_pixel(at, y, colors[static_cast<std::size_t>(at - x)]);
        return;
    }
    for (int at = from; at < to; ++at) {
        Color const color = colors[static_cast<std::size_t>(at - x)];
        if (color.a == 255)
            write_raw(at, y, color);
        else if (color.a != 0)
            blend_raw(at, y, color);
    }
}

void Bitmap::blend_raw(int x, int y, Color color)
{
    if (color.a == 0)
        return;
    if (color.a == 255) {
        write_raw(x, y, color);
        return;
    }

    Color const dst = pixel(x, y);

    unsigned const src_alpha = color.a;
    unsigned const inverse = 255u - src_alpha;

    // Destination's surviving contribution, already scaled by (1 - src_alpha).
    unsigned const dst_contrib = (static_cast<unsigned>(dst.a) * inverse + 127u) / 255u;
    unsigned const out_alpha = src_alpha + dst_contrib;
    if (out_alpha == 0) {
        write_raw(x, y, Color::rgba(0, 0, 0, 0));
        return;
    }

    auto const channel = [&](std::uint8_t src_c, std::uint8_t dst_c) {
        unsigned const value = (static_cast<unsigned>(src_c) * src_alpha
                                   + static_cast<unsigned>(dst_c) * dst_contrib
                                   + out_alpha / 2u)
            / out_alpha;
        return static_cast<std::uint8_t>(std::min(value, 255u));
    };

    write_raw(x, y,
        Color { channel(color.r, dst.r),
            channel(color.g, dst.g),
            channel(color.b, dst.b),
            static_cast<std::uint8_t>(std::min(out_alpha, 255u)) });
}

void Bitmap::fill_rect(Rect rect, Color color)
{
    if (rect.is_empty() || color.a == 0)
        return;

    int x0 = std::max(rect.x, 0);
    int y0 = std::max(rect.y, 0);
    int x1 = std::min(rect.right(), m_width);
    int y1 = std::min(rect.bottom(), m_height);
    if (m_clip) {
        x0 = std::max(x0, m_clip->x);
        y0 = std::max(y0, m_clip->y);
        x1 = std::min(x1, m_clip->right());
        y1 = std::min(y1, m_clip->bottom());
    }

    bool const opaque = color.a == 255;
    if (x1 <= x0 || y1 <= y0)
        return;
    if (m_round_clips.empty()) {
        // Inside every clip already: a row at a time, as set_pixel and
        // blend_pixel would have written each pixel.
        if (opaque) {
            std::uint8_t const pattern[4] = { color.r, color.g, color.b, color.a };
            for (int y = y0; y < y1; ++y) {
                std::uint8_t* row = m_pixels.data() + offset_of(x0, y);
                for (int x = x0; x < x1; ++x, row += 4)
                    std::memcpy(row, pattern, 4);
            }
        } else {
            // Over a pixel that is opaque the blend comes to a function of
            // each channel alone (the destination's share is what the
            // color leaves, and the sum is whole): tabled once, and read
            // for every such pixel. Any other pixel is blended in full.
            unsigned const src_alpha = color.a;
            unsigned const inverse = 255u - src_alpha;
            std::uint8_t table[3][256];
            std::uint8_t const channels[3] = { color.r, color.g, color.b };
            for (int channel = 0; channel < 3; ++channel) {
                unsigned const laid = static_cast<unsigned>(channels[channel]) * src_alpha + 127u;
                for (unsigned under = 0; under < 256; ++under)
                    table[channel][under] = static_cast<std::uint8_t>(std::min((laid + under * inverse) / 255u, 255u));
            }
            for (int y = y0; y < y1; ++y) {
                std::uint8_t* row = m_pixels.data() + offset_of(x0, y);
                for (int x = x0; x < x1; ++x, row += 4) {
                    if (row[3] == 255) {
                        row[0] = table[0][row[0]];
                        row[1] = table[1][row[1]];
                        row[2] = table[2][row[2]];
                    } else {
                        blend_raw(x, y, color);
                    }
                }
            }
        }
        return;
    }
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            if (opaque)
                set_pixel(x, y, color);
            else
                blend_pixel(x, y, color);
        }
    }
}

void Bitmap::punch(Rect rect)
{
    if (rect.is_empty())
        return;
    int x0 = std::max(rect.x, 0);
    int y0 = std::max(rect.y, 0);
    int x1 = std::min(rect.right(), m_width);
    int y1 = std::min(rect.bottom(), m_height);
    if (m_clip) {
        x0 = std::max(x0, m_clip->x);
        y0 = std::max(y0, m_clip->y);
        x1 = std::min(x1, m_clip->right());
        y1 = std::min(y1, m_clip->bottom());
    }
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            unsigned const coverage = m_round_clips.empty() ? 255u : round_clip_coverage(x, y);
            if (coverage == 0)
                continue;
            if (coverage == 255) {
                write_raw(x, y, Color::rgba(0, 0, 0, 0));
                continue;
            }
            std::size_t const at = offset_of(x, y) + 3u;
            m_pixels[at] = static_cast<std::uint8_t>((static_cast<unsigned>(m_pixels[at]) * (255u - coverage) + 127u) / 255u);
        }
    }
}

void Bitmap::punch(Rect rect, std::vector<std::uint8_t> const& coverage)
{
    if (rect.is_empty() || coverage.size() < static_cast<std::size_t>(rect.width) * static_cast<std::size_t>(rect.height))
        return;
    int const x0 = std::max(rect.x, 0);
    int const y0 = std::max(rect.y, 0);
    int const x1 = std::min(rect.right(), m_width);
    int const y1 = std::min(rect.bottom(), m_height);
    for (int y = y0; y < y1; ++y) {
        std::uint8_t const* const row = coverage.data() + static_cast<std::size_t>(y - rect.y) * static_cast<std::size_t>(rect.width);
        for (int x = x0; x < x1; ++x) {
            unsigned covered = row[x - rect.x];
            if (covered == 0 || !writable(x, y))
                continue;
            if (!m_round_clips.empty())
                covered = (covered * round_clip_coverage(x, y) + 127u) / 255u;
            if (covered == 255) {
                write_raw(x, y, Color::rgba(0, 0, 0, 0));
                continue;
            }
            std::size_t const at = offset_of(x, y) + 3u;
            m_pixels[at] = static_cast<std::uint8_t>((static_cast<unsigned>(m_pixels[at]) * (255u - covered) + 127u) / 255u);
        }
    }
}

namespace {

// The corner radius a rectangle of this size can carry.
int fitted_radius(Rect const& rect, int radius)
{
    return std::max(0, std::min({ radius, rect.width / 2, rect.height / 2 }));
}

// How far a corner row is inset: to where its pixel centers fall inside
// the corner circle; distances are kept doubled so the half-pixel centers
// stay integral. Row 0 is the outermost.
int corner_inset(int r, int row)
{
    int const rr4 = 4 * r * r;
    int const dy2 = 2 * (r - row) - 1;
    for (int col = 0; col < r; ++col) {
        int const dx2 = 2 * (r - col) - 1;
        if (dx2 * dx2 + dy2 * dy2 <= rr4)
            return col;
    }
    return r;
}

// The columns [from, to) of a rounded rectangle on the row `y`; empty
// (from == to) on a row the shape does not reach.
void round_rect_span(Rect const& rect, int r, int y, int& from, int& to)
{
    from = to = 0;
    if (y < rect.y || y >= rect.bottom())
        return;
    int const from_edge = std::min(y - rect.y, rect.bottom() - 1 - y);
    int const inset = from_edge < r ? corner_inset(r, from_edge) : 0;
    from = rect.x + inset;
    to = std::max(from, rect.right() - inset);
}

}

void Bitmap::fill_round_rect(Rect rect, int radius, Color color)
{
    if (rect.is_empty() || color.a == 0)
        return;
    int const r = fitted_radius(rect, radius);
    if (r == 0) {
        fill_rect(rect, color);
        return;
    }
    // The band between the corner rows is a plain rectangle.
    fill_rect(Rect { rect.x, rect.y + r, rect.width, rect.height - 2 * r }, color);
    for (int row = 0; row < r; ++row) {
        int const inset = corner_inset(r, row);
        fill_rect(Rect { rect.x + inset, rect.y + row, rect.width - 2 * inset, 1 }, color);
        fill_rect(Rect { rect.x + inset, rect.bottom() - 1 - row, rect.width - 2 * inset, 1 },
            color);
    }
}

std::vector<Rect> Bitmap::round_rect_bands(Rect rect, int radius)
{
    std::vector<Rect> bands;
    if (rect.is_empty())
        return bands;
    int const r = fitted_radius(rect, radius);
    for (int row = 0; row < r; ++row) {
        int const inset = corner_inset(r, row);
        bands.push_back(Rect { rect.x + inset, rect.y + row, rect.width - 2 * inset, 1 });
    }
    if (rect.height - 2 * r > 0)
        bands.push_back(Rect { rect.x, rect.y + r, rect.width, rect.height - 2 * r });
    for (int row = r - 1; row >= 0; --row) {
        int const inset = corner_inset(r, row);
        bands.push_back(Rect { rect.x + inset, rect.bottom() - 1 - row, rect.width - 2 * inset, 1 });
    }
    return bands;
}

void Bitmap::fill_round_box(Rect rect, int radius, int border_width, Color border, Color fill)
{
    if (rect.is_empty())
        return;
    int const width = std::max(0, border_width);
    Rect const inner { rect.x + width, rect.y + width, rect.width - 2 * width, rect.height - 2 * width };
    int const outer_r = fitted_radius(rect, radius);
    int const inner_r = inner.is_empty() ? 0 : fitted_radius(inner, std::max(0, radius - width));
    for (int y = rect.y; y < rect.bottom(); ++y) {
        int outer_from = 0;
        int outer_to = 0;
        round_rect_span(rect, outer_r, y, outer_from, outer_to);
        int inner_from = outer_to;
        int inner_to = outer_to;
        if (!inner.is_empty()) {
            int from = 0;
            int to = 0;
            round_rect_span(inner, inner_r, y, from, to);
            if (to > from) {
                inner_from = std::clamp(from, outer_from, outer_to);
                inner_to = std::clamp(to, inner_from, outer_to);
            }
        }
        // The border on either side of the inside, the inside between: no
        // pixel takes both.
        fill_rect(Rect { outer_from, y, inner_from - outer_from, 1 }, border);
        fill_rect(Rect { inner_from, y, inner_to - inner_from, 1 }, fill);
        fill_rect(Rect { inner_to, y, outer_to - inner_to, 1 }, border);
    }
}

void Bitmap::fill_rounded(RoundedRect const& shape, Color color)
{
    if (color.a == 0 || shape.is_empty())
        return;
    // The shape is in the plane's coordinates, this bitmap's pixels from
    // its origin on (set_origin): `x` and `y` below are the bitmap's own,
    // and the shape is asked about the plane's.
    Rect area = shape.bounds();
    area.x -= m_origin_x;
    area.y -= m_origin_y;
    if (shape.is_rectangular()) {
        fill_rect(area, color);
        return;
    }
    int x0 = std::max(area.x, 0);
    int y0 = std::max(area.y, 0);
    int x1 = std::min(area.right(), m_width);
    int y1 = std::min(area.bottom(), m_height);
    if (m_clip) {
        x0 = std::max(x0, m_clip->x);
        y0 = std::max(y0, m_clip->y);
        x1 = std::min(x1, m_clip->right());
        y1 = std::min(y1, m_clip->bottom());
    }
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            unsigned const covered = shape.coverage(x + m_origin_x, y + m_origin_y);
            if (covered == 0)
                continue;
            if (covered == 255)
                blend_pixel(x, y, color);
            else
                blend_pixel(x, y, faded(color, covered));
        }
    }
}

void Bitmap::fill_ring(RoundedRect const& outer, RoundedRect const& inner,
    std::function<bool(float, float, Color&)> const& color_at)
{
    if (outer.is_empty())
        return;
    // The shapes are in the plane's coordinates, and so are `x` and `y`
    // below; a pixel is written at its place from this bitmap's origin.
    Rect const area = outer.bounds();
    int x0 = std::max(area.x, m_origin_x);
    int y0 = std::max(area.y, m_origin_y);
    int x1 = std::min(area.right(), m_origin_x + m_width);
    int y1 = std::min(area.bottom(), m_origin_y + m_height);
    if (m_clip) {
        x0 = std::max(x0, m_clip->x + m_origin_x);
        y0 = std::max(y0, m_clip->y + m_origin_y);
        x1 = std::min(x1, m_clip->right() + m_origin_x);
        y1 = std::min(y1, m_clip->bottom() + m_origin_y);
    }
    for (int y = y0; y < y1; ++y) {
        // The columns this row lies wholly inside the inner shape hold
        // none of the ring: on a big box that is nearly the whole row.
        int hollow_from = x1;
        int hollow_to = x1;
        float top_left = 0;
        float top_right = 0;
        float bottom_left = 0;
        float bottom_right = 0;
        if (inner.span_at(static_cast<float>(y), top_left, top_right)
            && inner.span_at(static_cast<float>(y + 1) - 0.001f, bottom_left, bottom_right)) {
            int const from = static_cast<int>(std::ceil(std::max(top_left, bottom_left)));
            int const to = static_cast<int>(std::floor(std::min(top_right, bottom_right)));
            if (to > from) {
                hollow_from = std::max(x0, from);
                hollow_to = std::min(x1, to);
            }
        }
        for (int x = x0; x < x1; ++x) {
            if (x >= hollow_from && x < hollow_to) {
                x = hollow_to - 1;
                continue;
            }
            unsigned const outside = outer.coverage(x, y);
            if (outside == 0)
                continue;
            unsigned const inside = inner.coverage(x, y);
            if (inside >= outside)
                continue;
            Color color;
            if (!color_at(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, color))
                continue;
            if (color.a == 0)
                continue;
            blend_pixel(x - m_origin_x, y - m_origin_y, faded(color, outside - inside));
        }
    }
}

void Bitmap::blit(Bitmap const& source, int x, int y)
{
    if (!m_round_clips.empty()) {
        // Row copies cannot fade a curve: fall back to per-pixel writes.
        for (int row = 0; row < source.height(); ++row)
            for (int column = 0; column < source.width(); ++column)
                set_pixel(x + column, y + row, source.pixel(column, row));
        return;
    }
    int x0 = std::max(x, 0);
    int y0 = std::max(y, 0);
    int x1 = std::min(x + source.width(), m_width);
    int y1 = std::min(y + source.height(), m_height);
    if (m_clip) {
        x0 = std::max(x0, m_clip->x);
        y0 = std::max(y0, m_clip->y);
        x1 = std::min(x1, m_clip->right());
        y1 = std::min(y1, m_clip->bottom());
    }
    if (x1 <= x0 || y1 <= y0)
        return;
    std::size_t const row_bytes = static_cast<std::size_t>(x1 - x0) * 4u;
    for (int row = y0; row < y1; ++row) {
        std::size_t const from = source.offset_of(x0 - x, row - y);
        std::size_t const to = offset_of(x0, row);
        std::copy_n(source.m_pixels.data() + from, row_bytes, m_pixels.data() + to);
    }
}

void Bitmap::draw(Bitmap const& source, int x, int y)
{
    int x0 = std::max(x, 0);
    int y0 = std::max(y, 0);
    int x1 = std::min(x + source.width(), m_width);
    int y1 = std::min(y + source.height(), m_height);
    if (m_clip) {
        x0 = std::max(x0, m_clip->x);
        y0 = std::max(y0, m_clip->y);
        x1 = std::min(x1, m_clip->right());
        y1 = std::min(y1, m_clip->bottom());
    }
    if (x1 <= x0 || y1 <= y0)
        return;
    if (!m_round_clips.empty()) {
        for (int row = y0; row < y1; ++row) {
            for (int column = x0; column < x1; ++column)
                blend_pixel(column, row, source.pixel(column - x, row - y));
        }
        return;
    }
    // No curve to fade by: a row at a time, a pixel that is transparent
    // passed over, one that is opaque stored, and only the rest blended —
    // the bytes the pixel-by-pixel way writes, reached without its tests.
    for (int row = y0; row < y1; ++row) {
        std::uint8_t const* from = source.m_pixels.data() + source.offset_of(x0 - x, row - y);
        std::uint8_t* to = m_pixels.data() + offset_of(x0, row);
        for (int column = x0; column < x1; ++column, from += 4, to += 4) {
            if (from[3] == 0)
                continue;
            if (from[3] == 255) {
                to[0] = from[0];
                to[1] = from[1];
                to[2] = from[2];
                to[3] = 255;
                continue;
            }
            blend_raw(column, row, Color::rgba(from[0], from[1], from[2], from[3]));
        }
    }
}

void Bitmap::blend_over(Bitmap const& source, int x, int y, float alpha)
{
    if (alpha <= 0)
        return;
    // Whole 255ths, so the same bytes come out on every machine: the
    // reference pictures are compared byte for byte on three of them.
    int const weight = std::clamp(static_cast<int>(alpha * 255.0f + 0.5f), 0, 255);
    if (weight == 0)
        return;
    int const x0 = std::max(x, 0);
    int const y0 = std::max(y, 0);
    int const x1 = std::min(x + source.width(), m_width);
    int const y1 = std::min(y + source.height(), m_height);
    auto const towards = [weight](std::uint8_t from, std::uint8_t to) {
        int const moved
            = static_cast<int>(from) * (255 - weight) + static_cast<int>(to) * weight;
        return static_cast<std::uint8_t>((moved + 127) / 255);
    };
    for (int row = y0; row < y1; ++row) {
        for (int column = x0; column < x1; ++column) {
            if (!writable(column, row))
                continue;
            Color const under = pixel(column, row);
            Color const over = source.pixel(column - x, row - y);
            if (under.r == over.r && under.g == over.g && under.b == over.b && under.a == over.a)
                continue; // the group never touched this pixel
            if (over.a != 255 && under.a == 255) {
                // Less there than the backdrop it began as: the group has
                // an opening in it (punch), with or without something laid
                // over that. Colour counts by how much of it there is, so
                // the move is made on colour times alpha — the backdrop
                // keeps its own colour and loses only its share.
                unsigned const w = static_cast<unsigned>(weight);
                unsigned const alpha_scaled = 255u * (255u - w) + static_cast<unsigned>(over.a) * w;
                if (alpha_scaled == 0) {
                    write_raw(column, row, Color::rgba(0, 0, 0, 0));
                    continue;
                }
                auto const moved = [&](std::uint8_t from, std::uint8_t to) {
                    unsigned const scaled = static_cast<unsigned>(from) * 255u * (255u - w)
                        + static_cast<unsigned>(to) * static_cast<unsigned>(over.a) * w;
                    return static_cast<std::uint8_t>(std::min(255u, (scaled + alpha_scaled / 2u) / alpha_scaled));
                };
                write_raw(column, row,
                    Color { moved(under.r, over.r), moved(under.g, over.g), moved(under.b, over.b),
                        static_cast<std::uint8_t>((alpha_scaled + 127u) / 255u) });
                continue;
            }
            write_raw(column, row,
                Color { towards(under.r, over.r), towards(under.g, over.g),
                    towards(under.b, over.b), towards(under.a, over.a) });
        }
    }
}

void Bitmap::draw_scaled(Bitmap const& source, Rect dest)
{
    if (dest.is_empty() || source.width() <= 0 || source.height() <= 0)
        return;
    int const source_width = source.width();
    int const source_height = source.height();
    int x0 = std::max(dest.x, 0);
    int y0 = std::max(dest.y, 0);
    int x1 = std::min(dest.right(), m_width);
    int y1 = std::min(dest.bottom(), m_height);
    if (m_clip) {
        // Nothing outside the clip is written, so nothing there is worked
        // out: a wide picture shown through a narrow clip costs the clip.
        x0 = std::max(x0, m_clip->x);
        y0 = std::max(y0, m_clip->y);
        x1 = std::min(x1, m_clip->right());
        y1 = std::min(y1, m_clip->bottom());
    }
    // The source span each destination row or column covers.
    auto const span = [](int index, int source_size, int dest_size, int& from, int& to) {
        from = static_cast<int>(static_cast<std::int64_t>(index) * source_size / dest_size);
        to = static_cast<int>(static_cast<std::int64_t>(index + 1) * source_size / dest_size);
        if (to <= from)
            to = from + 1;
        to = std::min(to, source_size);
    };
    if (x0 >= x1 || y0 >= y1)
        return;
    // Each column's span is the same on every row: worked out once.
    std::vector<int> spans(static_cast<std::size_t>(x1 - x0) * 2);
    for (int x = x0; x < x1; ++x)
        span(x - dest.x, source_width, dest.width, spans[static_cast<std::size_t>(x - x0) * 2], spans[static_cast<std::size_t>(x - x0) * 2 + 1]);
    // Shown at its own size or larger, every destination pixel is one
    // source pixel and the averaging below comes to that pixel itself: it
    // is laid down as blend_pixel would lay it, without the sums. (Under a
    // rounded clip every pixel is asked of the clip, as before.)
    bool const one_to_one = dest.width >= source_width && dest.height >= source_height && m_round_clips.empty();
    for (int y = y0; y < y1; ++y) {
        int sy0 = 0;
        int sy1 = 0;
        span(y - dest.y, source_height, dest.height, sy0, sy1);
        if (one_to_one) {
            for (int x = x0; x < x1; ++x) {
                Color const c = source.pixel(spans[static_cast<std::size_t>(x - x0) * 2], sy0);
                if (c.a == 255)
                    write_raw(x, y, c);
                else if (c.a != 0)
                    blend_raw(x, y, c);
            }
            continue;
        }
        for (int x = x0; x < x1; ++x) {
            int const sx0 = spans[static_cast<std::size_t>(x - x0) * 2];
            int const sx1 = spans[static_cast<std::size_t>(x - x0) * 2 + 1];
            std::uint32_t sum_r = 0;
            std::uint32_t sum_g = 0;
            std::uint32_t sum_b = 0;
            std::uint32_t sum_a = 0;
            std::uint32_t count = 0;
            for (int sy = sy0; sy < sy1; ++sy) {
                for (int sx = sx0; sx < sx1; ++sx) {
                    Color const c = source.pixel(sx, sy);
                    sum_r += static_cast<std::uint32_t>(c.r) * c.a;
                    sum_g += static_cast<std::uint32_t>(c.g) * c.a;
                    sum_b += static_cast<std::uint32_t>(c.b) * c.a;
                    sum_a += c.a;
                    ++count;
                }
            }
            if (sum_a == 0)
                continue;
            blend_pixel(x, y,
                Color::rgba(static_cast<std::uint8_t>(sum_r / sum_a), static_cast<std::uint8_t>(sum_g / sum_a),
                    static_cast<std::uint8_t>(sum_b / sum_a), static_cast<std::uint8_t>(sum_a / count)));
        }
    }
}

void Bitmap::draw_scaled_opaque(Bitmap const& source, Rect dest)
{
    if (dest.is_empty() || source.width() <= 0 || source.height() <= 0)
        return;
    int x0 = std::max(dest.x, 0);
    int y0 = std::max(dest.y, 0);
    int x1 = std::min(dest.right(), m_width);
    int y1 = std::min(dest.bottom(), m_height);
    if (m_clip) {
        x0 = std::max(x0, m_clip->x);
        y0 = std::max(y0, m_clip->y);
        x1 = std::min(x1, m_clip->right());
        y1 = std::min(y1, m_clip->bottom());
    }
    if (x0 >= x1 || y0 >= y1)
        return;
    SmoothRows rows(source, dest, x0, x1);
    std::vector<std::uint8_t> mixed(static_cast<std::size_t>(x1 - x0) * 4);
    for (int y = y0; y < y1; ++y) {
        rows.row(y, mixed.data());
        // The part of the row every rounded clip covers whole, at the top
        // of the row and at its bottom: written straight. The pixels a
        // curve crosses go through the blend, which fades them by coverage.
        int inside_from = x0;
        int inside_to = x1;
        for (RoundedRect const& shape : m_round_clips) {
            float top_left = 0;
            float top_right = 0;
            float bottom_left = 0;
            float bottom_right = 0;
            if (!shape.span_at(static_cast<float>(y), top_left, top_right)
                || !shape.span_at(static_cast<float>(y + 1), bottom_left, bottom_right)) {
                inside_to = inside_from;
                break;
            }
            inside_from = std::max(inside_from, static_cast<int>(std::ceil(std::max(top_left, bottom_left))));
            inside_to = std::min(inside_to, static_cast<int>(std::floor(std::min(top_right, bottom_right))));
        }
        std::uint8_t* const out = m_pixels.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(m_width) + static_cast<std::size_t>(x0)) * 4;
        auto const blended = [&](int from, int to) {
            for (int x = from; x < to; ++x) {
                std::uint8_t const* const in = mixed.data() + static_cast<std::size_t>(x - x0) * 4;
                blend_pixel(x, y, Color::rgba(in[0], in[1], in[2], 255));
            }
        };
        inside_from = std::clamp(inside_from, x0, x1);
        inside_to = std::clamp(inside_to, inside_from, x1);
        blended(x0, inside_from);
        std::size_t const skipped = static_cast<std::size_t>(inside_from - x0) * 4;
        std::copy_n(mixed.data() + skipped, static_cast<std::size_t>(inside_to - inside_from) * 4, out + skipped);
        blended(inside_to, x1);
    }
}

SmoothRows::SmoothRows(Bitmap const& source, Rect dest, int x0, int x1)
    : m_source(source)
    , m_dest(dest)
{
    m_columns.reserve(static_cast<std::size_t>(std::max(0, x1 - x0)));
    for (int x = x0; x < x1; ++x)
        m_columns.push_back(tap(x - dest.x, dest.width, source.width()));
    if (!m_columns.empty()) {
        m_first = m_columns.front().first;
        m_count = m_columns.back().second + 1 - m_first;
        for (Tap& column : m_columns) {
            column.first = (column.first - m_first) * 4;
            column.second = (column.second - m_first) * 4;
        }
    }
    m_row.resize(m_count * 4);
}

// The two source pixels the center of pixel `at` of `dest_size` falls
// between, and the weight of the second in 256ths. The center of pixel i
// lands at ((2i + 1) * source - dest) / (2 * dest) in the source, clamped
// to the picture.
SmoothRows::Tap SmoothRows::tap(int at, int dest_size, int source_size)
{
    std::int64_t const numerator = ((2 * static_cast<std::int64_t>(at) + 1) * source_size - dest_size) * 256;
    std::int64_t const place = numerator <= 0 ? 0 : numerator / (2 * static_cast<std::int64_t>(dest_size));
    int first = static_cast<int>(place >> 8);
    int weight = static_cast<int>(place & 255);
    if (first >= source_size - 1) {
        first = source_size - 1;
        weight = 0;
    }
    return { static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(std::min(first + 1, source_size - 1)), static_cast<std::uint32_t>(weight) };
}

void SmoothRows::row(int y, std::uint8_t* out)
{
    if (m_columns.empty())
        return;
    // Down first, over the whole of the row, then across: the sum is the
    // same whole numbers either way, and both are plain loops.
    Tap const down = tap(y - m_dest.y, m_dest.height, m_source.height());
    std::size_t const stride = static_cast<std::size_t>(m_source.width()) * 4;
    std::uint8_t const* const upper = m_source.pixels().data() + down.first * stride + std::size_t { m_first } * 4;
    std::uint8_t const* const lower = m_source.pixels().data() + down.second * stride + std::size_t { m_first } * 4;
    std::uint16_t* const mixed = m_row.data();
    std::size_t const bytes = m_row.size();
    unsigned const of_lower = down.weight;
    unsigned const of_upper = 256 - of_lower;
    for (std::size_t i = 0; i < bytes; ++i)
        mixed[i] = static_cast<std::uint16_t>(upper[i] * of_upper + lower[i] * of_lower);
    for (Tap const& column : m_columns) {
        std::uint16_t const* const left = mixed + column.first;
        std::uint16_t const* const right = mixed + column.second;
        std::uint32_t const of_right = column.weight;
        std::uint32_t const of_left = 256 - of_right;
        for (std::size_t k = 0; k < 4; ++k)
            out[k] = static_cast<std::uint8_t>((left[k] * of_left + right[k] * of_right + (1u << 15)) >> 16);
        out[3] = 255;
        out += 4;
    }
}

void Bitmap::draw_transformed(Bitmap const& source, std::array<double, 9> const& h, float opacity, bool solid_edges)
{
    int const source_width = source.width();
    int const source_height = source.height();
    if (source_width <= 0 || source_height <= 0 || !(opacity > 0))
        return;
    // Back from a pixel here to the point of the source it shows: the
    // inverse, to within a factor that the division takes out.
    double const det = h[0] * (h[4] * h[8] - h[5] * h[7]) - h[1] * (h[3] * h[8] - h[5] * h[6]) + h[2] * (h[3] * h[7] - h[4] * h[6]);
    if (!(std::abs(det) > 1e-12))
        return; // flattened to a line or a point
    std::array<double, 9> const back {
        (h[4] * h[8] - h[5] * h[7]) / det, (h[2] * h[7] - h[1] * h[8]) / det, (h[1] * h[5] - h[2] * h[4]) / det,
        (h[5] * h[6] - h[3] * h[8]) / det, (h[0] * h[8] - h[2] * h[6]) / det, (h[2] * h[3] - h[0] * h[5]) / det,
        (h[3] * h[7] - h[4] * h[6]) / det, (h[1] * h[6] - h[0] * h[7]) / det, (h[0] * h[4] - h[1] * h[3]) / det,
    };
    // How far past its edges it is drawn: half a pixel for the smooth edge,
    // or enough that a solid one covers every pixel its shape touches at
    // half its size.
    double const reach = solid_edges ? 2.0 : 0.5;
    // Where the source lands, that much of its edge included: the
    // box around its corners, or everything when one is behind the viewer.
    int x0 = 0;
    int y0 = 0;
    int x1 = m_width;
    int y1 = m_height;
    {
        double left = 1e18, top = 1e18, right = -1e18, bottom = -1e18;
        bool all_in_front = true;
        for (int corner = 0; corner < 4; ++corner) {
            double const sx = (corner & 1) ? source_width + reach : -reach;
            double const sy = (corner & 2) ? source_height + reach : -reach;
            double const w = h[6] * sx + h[7] * sy + h[8];
            if (!(w > 1e-9)) {
                all_in_front = false;
                break;
            }
            double const tx = (h[0] * sx + h[1] * sy + h[2]) / w;
            double const ty = (h[3] * sx + h[4] * sy + h[5]) / w;
            left = std::min(left, tx);
            top = std::min(top, ty);
            right = std::max(right, tx);
            bottom = std::max(bottom, ty);
        }
        if (all_in_front) {
            x0 = std::max(x0, static_cast<int>(std::floor(std::clamp(left, -1e9, 1e9))));
            y0 = std::max(y0, static_cast<int>(std::floor(std::clamp(top, -1e9, 1e9))));
            x1 = std::min(x1, static_cast<int>(std::ceil(std::clamp(right, -1e9, 1e9))));
            y1 = std::min(y1, static_cast<int>(std::ceil(std::clamp(bottom, -1e9, 1e9))));
        }
    }
    if (m_clip) {
        x0 = std::max(x0, m_clip->x);
        y0 = std::max(y0, m_clip->y);
        x1 = std::min(x1, m_clip->right());
        y1 = std::min(y1, m_clip->bottom());
    }
    if (x0 >= x1 || y0 >= y1)
        return;
    std::uint8_t const* const pixels = source.m_pixels.data();
    // A source pixel premultiplied, transparent past the edges.
    auto const tap = [&](int sx, int sy, float weight, float* sum) {
        if (weight <= 0 || sx < 0 || sy < 0 || sx >= source_width || sy >= source_height)
            return;
        std::uint8_t const* const at = pixels + (static_cast<std::size_t>(sy) * static_cast<std::size_t>(source_width) + static_cast<std::size_t>(sx)) * 4u;
        float const alpha = static_cast<float>(at[3]) * (weight / 255.0f);
        sum[0] += static_cast<float>(at[0]) * alpha;
        sum[1] += static_cast<float>(at[1]) * alpha;
        sum[2] += static_cast<float>(at[2]) * alpha;
        sum[3] += alpha;
    };
    for (int y = y0; y < y1; ++y) {
        double const py = y + 0.5;
        for (int x = x0; x < x1; ++x) {
            double const px = x + 0.5;
            double const bw = back[6] * px + back[7] * py + back[8];
            if (std::abs(bw) < 1e-12)
                continue;
            double sx = (back[0] * px + back[1] * py + back[2]) / bw;
            double sy = (back[3] * px + back[4] * py + back[5]) / bw;
            double const furthest = solid_edges ? reach : 1.0;
            if (!(sx > -furthest && sy > -furthest && sx < source_width + furthest && sy < source_height + furthest))
                continue;
            // In front of the viewer, as the way there sees it.
            if (!(h[6] * sx + h[7] * sy + h[8] > 0))
                continue;
            if (solid_edges) {
                sx = std::clamp(sx, 0.5, source_width - 0.5);
                sy = std::clamp(sy, 0.5, source_height - 0.5);
            }
            double const u = sx - 0.5;
            double const v = sy - 0.5;
            int const left = static_cast<int>(std::floor(u));
            int const top = static_cast<int>(std::floor(v));
            auto const fx = static_cast<float>(u - left);
            auto const fy = static_cast<float>(v - top);
            float sum[4] = { 0, 0, 0, 0 };
            tap(left, top, (1 - fx) * (1 - fy), sum);
            tap(left + 1, top, fx * (1 - fy), sum);
            tap(left, top + 1, (1 - fx) * fy, sum);
            tap(left + 1, top + 1, fx * fy, sum);
            float const alpha = sum[3] * opacity;
            if (!(alpha > 0))
                continue;
            if (!m_round_clips.empty()) {
                auto const channel = [&](float premultiplied) {
                    return static_cast<std::uint8_t>(std::clamp(std::lround(premultiplied / sum[3]), 0L, 255L));
                };
                blend_pixel(x, y, Color::rgba(channel(sum[0]), channel(sum[1]), channel(sum[2]),
                                      static_cast<std::uint8_t>(std::clamp(std::lround(alpha * 255.0f), 0L, 255L))));
                continue;
            }
            // Over what is here: the colors premultiplied on both sides,
            // divided out once at the end.
            std::uint8_t* const to = m_pixels.data() + offset_of(x, y);
            float const under = static_cast<float>(to[3]) / 255.0f * (1 - alpha);
            float const out_alpha = alpha + under;
            if (!(out_alpha > 0))
                continue;
            for (std::size_t c = 0; c < 3; ++c) {
                float const mixed = (sum[c] * opacity + static_cast<float>(to[c]) * under) / out_alpha;
                to[c] = static_cast<std::uint8_t>(std::clamp(std::lround(mixed), 0L, 255L));
            }
            to[3] = static_cast<std::uint8_t>(std::clamp(std::lround(out_alpha * 255.0f), 0L, 255L));
        }
    }
}

}
