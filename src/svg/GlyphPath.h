#pragma once

// A glyph's contours as a path, y up, in font units times `scale`.

#include "svg/Raster.h"
#include "text/TrueType.h"

#include <optional>

namespace sashfold::svg {

inline Path glyph_path(text::GlyphOutline const& outline, double scale)
{
    // TrueType's quadratic contours: on-curve points joined by lines, an
    // off-curve point a control point, two in a row with the implied
    // on-curve point between them.
    Path path;
    std::size_t start = 0;
    auto const point = [&](text::GlyphPoint const& p) {
        return Point { static_cast<float>(p.x * scale), static_cast<float>(p.y * scale) };
    };
    auto const mid = [](Point a, Point b) { return Point { (a.x + b.x) / 2, (a.y + b.y) / 2 }; };
    for (std::uint16_t const end_index : outline.contour_ends) {
        std::size_t const end = end_index;
        if (end < start || end >= outline.points.size()) {
            start = end + 1;
            continue;
        }
        std::size_t const n = end - start + 1;
        auto const at = [&](std::size_t i) { return outline.points[start + (i % n)]; };
        // Begin on an on-curve point (or the middle of the first two off-curve ones).
        std::size_t first = 0;
        while (first < n && !at(first).on_curve)
            ++first;
        Point begin;
        if (first == n) {
            begin = mid(point(at(0)), point(at(1)));
            first = 0;
        } else {
            begin = point(at(first));
        }
        path.move_to(begin);
        std::optional<Point> control;
        for (std::size_t k = 1; k <= n; ++k) {
            text::GlyphPoint const& p = at(first + k);
            Point const q = point(p);
            if (p.on_curve) {
                if (control)
                    path.quadratic_to(*control, q);
                else
                    path.line_to(q);
                control.reset();
            } else {
                if (control)
                    path.quadratic_to(*control, mid(*control, q));
                control = q;
            }
        }
        if (control)
            path.quadratic_to(*control, begin);
        path.close();
        start = end + 1;
    }
    return path;
}

}
