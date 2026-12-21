#pragma once

// The outline shape-outside gives a float (css-shapes-1 §6): what the lines
// beside it keep clear of, in place of its margin box.

#include "svg/Raster.h"

#include <optional>
#include <utility>
#include <vector>

namespace sashfold::layout {

struct FloatOutline {
    // A strip of a picture's shape: one row of its pixels, from the first
    // that counts to the last.
    struct Row {
        float top = 0;
        float bottom = 0;
        float left = 0;
        float right = 0;
    };
    std::vector<svg::Polygon> polygons; // the edges of a basic shape
    std::vector<Row> rows; // or of a picture
    float margin = 0; // shape-margin: how far the outline is grown, corners rounded

    // How far left and right the shape reaches anywhere within [y0, y1);
    // nullopt where it does not reach there at all.
    std::optional<std::pair<float, float>> reach(float y0, float y1) const;
};

}
