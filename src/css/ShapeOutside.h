#pragma once

// shape-outside and what goes with it (css-shapes-1 §6): the outline the
// lines beside a float follow in place of its margin box. And what every
// basic shape shares: how one is written and how two are mixed.

#include "css/ComputedStyle.h"

#include <functional>
#include <memory>
#include <string>

namespace sashfold::css {

struct ShapeOutside {
    std::shared_ptr<ClipPath const> shape; // a basic shape in its box, or the box alone
    BackgroundImage image; // or the picture whose alpha is the shape
    LengthPercent margin = LengthPercent::px(0); // shape-margin
    float threshold = 0; // shape-image-threshold

    // Whether there is a shape at all: `none` leaves the margin box.
    bool wraps() const { return shape != nullptr || !image.none(); }
};

void edit_shape_outside(ComputedStyle& style, std::function<void(ShapeOutside&)> const& change);

// A shape as its computed value is written; `usual` is the box that goes
// without saying.
std::string clip_path_text(ClipPath const& clip, ClipPath::Box usual, std::function<std::string(LengthPercent const&)> const& length_text);

// An object-view-box as it is written back: inset() in its shortest form,
// rect() and xywh() with their four values.
std::string object_view_box_text(ObjectViewBox const& box, std::function<std::string(LengthPercent const&)> const& length_text);

// `a` toward `b` by `p` (css-shapes-1 §3.3); null when the two do not mix.
std::shared_ptr<ClipPath const> interpolate_shapes(ClipPath const& a, ClipPath const& b, double p);

}
