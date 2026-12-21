#include "layout/FloatOutline.h"

#include <algorithm>
#include <cmath>

namespace sashfold::layout {

namespace {

struct Reach {
    std::optional<std::pair<float, float>> found;
    void take(float left, float right)
    {
        if (!found)
            found = std::pair { left, right };
        found->first = std::min(found->first, left);
        found->second = std::max(found->second, right);
    }
};

}

std::optional<std::pair<float, float>> FloatOutline::reach(float y0, float y1) const
{
    Reach reach;
    y1 = std::max(y1, y0);
    // How far to either side a point grown by the margin comes into the
    // band, being `away` above or below it.
    auto const spread = [this](float away) { return std::sqrt(std::max(0.0f, margin * margin - away * away)); };
    auto const away_of = [&](float top, float bottom) { return std::max({ 0.0f, y0 - bottom, top - y1 }); };
    // An edge a line only touches is not in its way.
    auto const touches = [&](float top, float bottom) { return margin == 0 ? (bottom > y0 || (top == bottom && top == y0)) && top < std::max(y1, y0 + 0.001f) : away_of(top, bottom) < margin; };
    for (Row const& row : rows) {
        if (!touches(row.top, row.bottom))
            continue;
        float const grown = spread(away_of(row.top, row.bottom));
        reach.take(row.left - grown, row.right + grown);
    }
    for (svg::Polygon const& polygon : polygons) {
        for (std::size_t i = 0; i < polygon.size(); ++i) {
            svg::Point a = polygon[i];
            svg::Point b = polygon[(i + 1) % polygon.size()];
            if (a.y > b.y)
                std::swap(a, b);
            if (!touches(a.y, b.y))
                continue;
            auto const x_at = [&](float y) { return b.y > a.y ? a.x + (b.x - a.x) * (y - a.y) / (b.y - a.y) : a.x; };
            // The part of the edge in the band is there as it is, grown
            // to its sides by the whole margin.
            float const in0 = std::max(a.y, y0);
            float const in1 = std::min(b.y, y1);
            if (in0 <= in1) {
                float const x0 = a.y == b.y ? std::min(a.x, b.x) : x_at(in0);
                float const x1 = a.y == b.y ? std::max(a.x, b.x) : x_at(in1);
                reach.take(std::min(x0, x1) - margin, std::max(x0, x1) + margin);
            }
            if (margin <= 0)
                continue;
            // What lies above or below it comes in by the rounded corner
            // its margin draws: followed along the edge in small steps.
            for (bool const above : { true, false }) {
                float const from = above ? std::max(a.y, y0 - margin) : std::max(a.y, y1);
                float const to = above ? std::min(b.y, y0) : std::min(b.y, y1 + margin);
                if (from > to)
                    continue;
                int const steps = std::clamp(static_cast<int>(std::ceil((to - from) * 4)), 1, 512);
                for (int step = 0; step <= steps; ++step) {
                    float const y = from + (to - from) * static_cast<float>(step) / static_cast<float>(steps);
                    float const grown = spread(above ? y0 - y : y - y1);
                    float const x0 = a.y == b.y ? std::min(a.x, b.x) : x_at(y);
                    float const x1 = a.y == b.y ? std::max(a.x, b.x) : x_at(y);
                    reach.take(x0 - grown, x1 + grown);
                }
            }
        }
    }
    return reach.found;
}

}
