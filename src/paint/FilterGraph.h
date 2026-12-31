#pragma once

// Filter primitives (filter-effects-1 §9) as a list of steps, each reading
// the source or the result of an earlier one: what an SVG <filter>, the
// canvas's filters and its layers are drawn through. Every length in a step
// is in pixels of the picture it is applied to.

#include "core/Bitmap.h"
#include "css/ComputedStyle.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::paint {

// A rectangle of whole pixels.
struct PixelRect {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;

    bool empty() const { return right <= left || bottom <= top; }
    PixelRect united(PixelRect const& other) const;
    PixelRect intersected(PixelRect const& other) const;
    // Every side moved out by so much, held to where numbers stay whole.
    PixelRect grown(int x, int y) const;
    PixelRect moved(int x, int y) const;
    bool operator==(PixelRect const&) const = default;
};

// A picture placed on an endless transparent plane: RGBA from 0 to 1, the
// colors premultiplied by the alpha, row-major over its rectangle.
struct PlacedLayer {
    int left = 0;
    int top = 0;
    int width = 0;
    int height = 0;
    std::vector<float> rgba;

    bool empty() const { return width <= 0 || height <= 0; }
    PixelRect rect() const { return { left, top, left + width, top + height }; }
    float* at(int x, int y)
    {
        return rgba.data() + (static_cast<std::size_t>(y - top) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x - left)) * 4u;
    }
    float const* at(int x, int y) const
    {
        return rgba.data() + (static_cast<std::size_t>(y - top) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x - left)) * 4u;
    }
    bool contains(int x, int y) const { return x >= left && y >= top && x < left + width && y < top + height; }
};

// How a feFunc element or a componentTransfer's function maps one channel.
struct TransferFunction {
    enum class Kind : std::uint8_t { Identity, Table, Discrete, Linear, Gamma };
    Kind kind = Kind::Identity;
    std::vector<float> table;
    float slope = 1;
    float intercept = 0;
    float amplitude = 1;
    float exponent = 1;
    float offset = 0;
    float apply(float value) const;
};

struct FilterStep {
    enum class Kind : std::uint8_t {
        Pass, // the input as it is
        Blur,
        DropShadow,
        ColorMatrix,
        ComponentTransfer,
        Convolve,
        Turbulence,
        Flood,
        Offset,
        Merge,
        Composite,
        Blend,
        Morphology,
        Displacement,
        Tile,
        Lighting,
    };
    // What a step reads: an earlier step by its index, or one of these.
    static constexpr int source_graphic = -1;
    static constexpr int source_alpha = -2;
    static constexpr int nothing = -3; // transparent black

    Kind kind = Kind::Pass;
    std::vector<int> inputs;
    // Made with a color that tells what the page's reader has visited or
    // chosen: a displacement by it would let its pixels be timed, so none
    // is done (filter-effects-1 §13).
    bool tainted = false;
    bool linear = false; // worked in linearRGB rather than sRGB
    // The part of the plane the result is cut to; none for all of it.
    std::optional<PixelRect> region;

    // Blur and DropShadow: the standard deviation along each axis.
    // Morphology: the radii. Displacement: the scale along each axis.
    double x_amount = 0;
    double y_amount = 0;
    // DropShadow and Offset.
    double dx = 0;
    double dy = 0;
    // DropShadow, Flood and Lighting.
    Color color { 0, 0, 0, 255 };
    float opacity = 1;
    std::array<float, 20> matrix {}; // ColorMatrix, row by row
    std::array<TransferFunction, 4> functions; // ComponentTransfer: R, G, B, A

    // Convolve.
    enum class Edge : std::uint8_t { None, Duplicate, Wrap };
    int columns = 0;
    int rows = 0;
    std::vector<float> kernel;
    float divisor = 1;
    float bias = 0;
    int target_x = 0;
    int target_y = 0;
    Edge edge = Edge::None;
    bool preserve_alpha = false;

    // Turbulence, its noise measured in the space `to_user` maps a pixel to.
    double frequency_x = 0;
    double frequency_y = 0;
    int octaves = 1;
    long seed = 0;
    bool stitch = false;
    bool fractal = false;
    std::array<double, 6> to_user { 1, 0, 0, 1, 0, 0 };
    // The primitive's own rectangle in that space, which stitching fits to.
    std::array<double, 4> tile { 0, 0, 0, 0 };

    // Composite: the operator, and the four numbers of `arithmetic`.
    enum class Operator : std::uint8_t { Over, In, Out, Atop, Xor, Lighter, Arithmetic };
    Operator op = Operator::Over;
    std::array<float, 4> k {};
    // Blend: a blend mode by its CSS name.
    std::string mode = "normal";
    bool dilate = false; // Morphology
    int x_channel = 3; // Displacement: which channel moves each axis
    int y_channel = 3;

    // Lighting.
    enum class Light : std::uint8_t { Distant, Point, Spot };
    Light light = Light::Distant;
    bool specular = false;
    float surface_scale = 1;
    float constant = 1;
    float shininess = 1; // specularExponent
    std::array<double, 3> position {}; // the light's, or for a distant one the direction to it
    std::array<double, 3> points_at {};
    double focus = 1; // the spot light's specularExponent
    std::optional<double> cone; // limitingConeAngle's cosine
};

using FilterGraph = std::vector<FilterStep>;

// The steps the shorthand filter functions stand for (filter-effects-1
// §12), added to a graph after what it already holds. `current` is the
// color a drop shadow written without one takes. A reference to an SVG
// filter is not among them: its caller adds that filter's own steps.
void append_function(FilterGraph& graph, css::FilterFunction const& function, Color current);

// feColorMatrix's named kinds as the matrices they stand for.
std::array<float, 20> saturate_matrix(float amount);
std::array<float, 20> hue_rotate_matrix(float degrees);
std::array<float, 20> luminance_to_alpha_matrix();

// How much of the source the graph reads to make `wanted` of its result.
PixelRect source_needed(FilterGraph const& graph, PixelRect const& wanted);

// The graph's result, no further than `wanted` reaches.
PlacedLayer apply_graph(FilterGraph const& graph, PlacedLayer source, PixelRect const& wanted);

// The graph with every length carried through a transform's linear part
// (a, b, c, d): offsets turned and scaled with it, blurs scaled.
FilterGraph transformed(FilterGraph graph, double a, double b, double c, double d);

}
