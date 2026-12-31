#include "paint/FilterGraph.h"

#include "paint/Blur.h"
#include "paint/Canvas2D.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <utility>

namespace sashfold::paint {

namespace {

// Pixels a step may work on at once: past this many it draws nothing
// rather than exhausting memory.
constexpr std::int64_t max_pixels = 64 * 1024 * 1024;
constexpr int farthest = 1 << 26;

int held(std::int64_t value) { return static_cast<int>(std::clamp<std::int64_t>(value, -farthest, farthest)); }
int whole(double value) { return static_cast<int>(std::lround(std::clamp(value, -1.0e6, 1.0e6))); }
int reach_of_blur(double sigma) { return sigma > 0 ? static_cast<int>(std::ceil(std::min(sigma, 1.0e5) * 3.0)) + 2 : 0; }

PlacedLayer blank(PixelRect const& rect)
{
    PlacedLayer out;
    if (rect.empty() || (static_cast<std::int64_t>(rect.right) - rect.left) * (static_cast<std::int64_t>(rect.bottom) - rect.top) > max_pixels)
        return out;
    out.left = rect.left;
    out.top = rect.top;
    out.width = rect.right - rect.left;
    out.height = rect.bottom - rect.top;
    out.rgba.assign(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height) * 4u, 0.0f);
    return out;
}

// The part of a layer inside a rectangle, or the whole rectangle with the
// layer in it when `fill` is set.
PlacedLayer cut(PlacedLayer const& in, PixelRect const& rect, bool fill = false)
{
    PixelRect const kept = in.empty() ? PixelRect {} : in.rect().intersected(rect);
    PlacedLayer out = blank(fill ? rect : kept);
    if (out.empty() || kept.empty())
        return out;
    for (int y = kept.top; y < kept.bottom; ++y)
        std::copy_n(in.at(kept.left, y), static_cast<std::size_t>(kept.right - kept.left) * 4u, out.at(kept.left, y));
    return out;
}

float to_linear(float v)
{
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}

float from_linear(float v)
{
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}

void convert(PlacedLayer& layer, float (*curve)(float))
{
    for (std::size_t i = 0; i + 3 < layer.rgba.size(); i += 4) {
        float const a = layer.rgba[i + 3];
        if (a <= 0)
            continue;
        for (std::size_t k = 0; k < 3; ++k)
            layer.rgba[i + k] = curve(std::clamp(layer.rgba[i + k] / a, 0.0f, 1.0f)) * a;
    }
}

void color_of(FilterStep const& step, float out[4])
{
    out[3] = static_cast<float>(step.color.a) / 255.0f * std::clamp(step.opacity, 0.0f, 1.0f);
    std::uint8_t const channels[3] = { step.color.r, step.color.g, step.color.b };
    for (int k = 0; k < 3; ++k) {
        float const v = static_cast<float>(channels[k]) / 255.0f;
        out[k] = (step.linear ? to_linear(v) : v) * out[3];
    }
}

// The layer blurred, over as much of `wanted` as the blur reaches.
PlacedLayer blurred(PlacedLayer const& in, double sigma_x, double sigma_y, PixelRect const& wanted)
{
    if (in.empty())
        return {};
    int const rx = reach_of_blur(sigma_x);
    int const ry = reach_of_blur(sigma_y);
    // What lies within reach of the wanted part, and room for it to spread.
    PixelRect const work = in.rect().grown(rx, ry).intersected(wanted.grown(rx, ry));
    PlacedLayer out = cut(in, work, true);
    if (out.empty())
        return out;
    std::size_t const area = static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height);
    std::vector<float> plane(area);
    for (std::size_t k = 0; k < 4; ++k) {
        for (std::size_t i = 0; i < area; ++i)
            plane[i] = out.rgba[i * 4 + k];
        gaussian_plane(plane, out.width, out.height, sigma_x, sigma_y);
        for (std::size_t i = 0; i < area; ++i)
            out.rgba[i * 4 + k] = plane[i];
    }
    return cut(out, wanted);
}

// Applies `change` to each pixel's straight color, and premultiplies again.
template<typename Change>
void each_straight(PlacedLayer& layer, Change const& change)
{
    for (std::size_t i = 0; i + 3 < layer.rgba.size(); i += 4) {
        float* const p = layer.rgba.data() + i;
        float c[4] = { 0, 0, 0, p[3] };
        if (p[3] > 0) {
            for (int k = 0; k < 3; ++k)
                c[k] = std::clamp(p[k] / p[3], 0.0f, 1.0f);
        }
        change(c);
        p[3] = std::clamp(c[3], 0.0f, 1.0f);
        for (int k = 0; k < 3; ++k)
            p[k] = std::clamp(c[k], 0.0f, 1.0f) * p[3];
    }
}

// Whether the step turns transparent black into something, and so draws
// over the whole of its region.
bool fills_region(FilterStep const& step)
{
    switch (step.kind) {
    case FilterStep::Kind::Flood:
    case FilterStep::Kind::Turbulence:
    case FilterStep::Kind::Tile:
    case FilterStep::Kind::Lighting: return true;
    case FilterStep::Kind::ColorMatrix: return step.matrix[19] > 0;
    case FilterStep::Kind::ComponentTransfer: return step.functions[3].apply(0) > 0;
    case FilterStep::Kind::Convolve: return step.bias != 0;
    case FilterStep::Kind::Composite: return step.op == FilterStep::Operator::Arithmetic && step.k[3] > 0;
    default: return false;
    }
}

// --- Turbulence (filter-effects-1 §9.21), the noise the specification gives ---

class Noise {
public:
    explicit Noise(long seed)
    {
        if (seed <= 0)
            seed = -(seed % (modulus - 1)) + 1;
        if (seed > modulus - 1)
            seed = modulus - 1;
        for (int k = 0; k < 4; ++k) {
            for (int i = 0; i < size; ++i) {
                m_lattice[i] = i;
                for (double& component : m_gradient[k][i]) {
                    seed = next(seed);
                    component = static_cast<double>((seed % (size + size)) - size) / size;
                }
                double const s = std::sqrt(m_gradient[k][i][0] * m_gradient[k][i][0] + m_gradient[k][i][1] * m_gradient[k][i][1]);
                if (s > 0) {
                    m_gradient[k][i][0] /= s;
                    m_gradient[k][i][1] /= s;
                }
            }
        }
        for (int i = size - 1; i > 0; --i) {
            seed = next(seed);
            std::swap(m_lattice[i], m_lattice[seed % size]);
        }
        for (int i = 0; i < size + 2; ++i) {
            m_lattice[size + i] = m_lattice[i];
            for (int k = 0; k < 4; ++k) {
                m_gradient[k][size + i][0] = m_gradient[k][i][0];
                m_gradient[k][size + i][1] = m_gradient[k][i][1];
            }
        }
    }

    double at(int channel, double x, double y, FilterStep const& step) const
    {
        double base_x = step.frequency_x;
        double base_y = step.frequency_y;
        bool const stitch = step.stitch && step.tile[2] > 0 && step.tile[3] > 0;
        Stitch fit;
        if (stitch) {
            // The frequencies moved to where the tile holds a whole number
            // of the lattice's cells.
            auto const settle = [](double& base, double length) {
                if (base == 0)
                    return;
                double const low = std::floor(length * base) / length;
                double const high = std::ceil(length * base) / length;
                base = low > 0 && base / low < high / base ? low : high;
            };
            settle(base_x, step.tile[2]);
            settle(base_y, step.tile[3]);
            fit.width = static_cast<int>(std::min(1.0e8, step.tile[2] * base_x + 0.5));
            fit.wrap_x = static_cast<int>(std::clamp(step.tile[0] * base_x, -1.0e8, 1.0e8)) + origin + fit.width;
            fit.height = static_cast<int>(std::min(1.0e8, step.tile[3] * base_y + 0.5));
            fit.wrap_y = static_cast<int>(std::clamp(step.tile[1] * base_y, -1.0e8, 1.0e8)) + origin + fit.height;
        }
        double sum = 0;
        double vx = x * base_x;
        double vy = y * base_y;
        double ratio = 1;
        for (int octave = 0; octave < step.octaves; ++octave) {
            double const n = noise(channel, vx, vy, stitch ? &fit : nullptr);
            sum += (step.fractal ? n : std::abs(n)) / ratio;
            vx *= 2;
            vy *= 2;
            ratio *= 2;
            if (stitch) {
                fit.width = std::min(fit.width, 1 << 28) * 2;
                fit.wrap_x = 2 * std::clamp(fit.wrap_x, -(1 << 28), 1 << 28) - origin;
                fit.height = std::min(fit.height, 1 << 28) * 2;
                fit.wrap_y = 2 * std::clamp(fit.wrap_y, -(1 << 28), 1 << 28) - origin;
            }
        }
        return step.fractal ? (sum + 1) / 2 : sum;
    }

private:
    static constexpr int size = 256;
    static constexpr long modulus = 2147483647;
    static constexpr int origin = 4096;

    struct Stitch {
        int width = 0;
        int height = 0;
        int wrap_x = 0;
        int wrap_y = 0;
    };

    static long next(long seed)
    {
        long result = 16807 * (seed % 127773) - 2836 * (seed / 127773);
        if (result <= 0)
            result += modulus;
        return result;
    }

    double noise(int channel, double x, double y, Stitch const* stitch) const
    {
        double const tx = std::clamp(x, -1.0e8, 1.0e8) + origin;
        double const ty = std::clamp(y, -1.0e8, 1.0e8) + origin;
        // Rounded down, so that the noise runs on past the origin.
        int bx0 = static_cast<int>(std::floor(tx));
        int by0 = static_cast<int>(std::floor(ty));
        double const rx0 = tx - bx0;
        double const ry0 = ty - by0;
        double const rx1 = rx0 - 1;
        double const ry1 = ry0 - 1;
        int bx1 = bx0 + 1;
        int by1 = by0 + 1;
        if (stitch) {
            if (bx0 >= stitch->wrap_x)
                bx0 -= stitch->width;
            if (bx1 >= stitch->wrap_x)
                bx1 -= stitch->width;
            if (by0 >= stitch->wrap_y)
                by0 -= stitch->height;
            if (by1 >= stitch->wrap_y)
                by1 -= stitch->height;
        }
        bx0 &= size - 1;
        bx1 &= size - 1;
        by0 &= size - 1;
        by1 &= size - 1;
        int const i = m_lattice[bx0];
        int const j = m_lattice[bx1];
        auto const curve = [](double t) { return t * t * (3 - 2 * t); };
        auto const dot = [&](int at, double rx, double ry) { return rx * m_gradient[channel][at][0] + ry * m_gradient[channel][at][1]; };
        double const sx = curve(rx0);
        double const sy = curve(ry0);
        double const u0 = dot(m_lattice[i + by0], rx0, ry0);
        double const v0 = dot(m_lattice[j + by0], rx1, ry0);
        double const u1 = dot(m_lattice[i + by1], rx0, ry1);
        double const v1 = dot(m_lattice[j + by1], rx1, ry1);
        double const a = u0 + sx * (v0 - u0);
        double const b = u1 + sx * (v1 - u1);
        return a + sy * (b - a);
    }

    int m_lattice[size + size + 2];
    double m_gradient[4][size + size + 2][2];
};

// --- The steps -----------------------------------------------------------------------

PlacedLayer convolved(FilterStep const& step, PlacedLayer const& in, PixelRect const& wanted)
{
    if (step.columns <= 0 || step.rows <= 0 || step.kernel.size() < static_cast<std::size_t>(step.columns) * static_cast<std::size_t>(step.rows))
        return cut(in, wanted);
    PixelRect const bounds = step.region.value_or(in.rect());
    PlacedLayer out = blank(fills_region(step) ? wanted : in.rect().grown(step.columns, step.rows).intersected(wanted));
    if (out.empty() || bounds.empty())
        return out;
    float const none[4] = { 0, 0, 0, 0 };
    auto const read = [&](int x, int y) -> float const* {
        // A picture with no region has no edge to read past.
        if (!step.region) {
        } else if (step.edge == FilterStep::Edge::Duplicate) {
            x = std::clamp(x, bounds.left, bounds.right - 1);
            y = std::clamp(y, bounds.top, bounds.bottom - 1);
        } else if (step.edge == FilterStep::Edge::Wrap) {
            int const w = bounds.right - bounds.left;
            int const h = bounds.bottom - bounds.top;
            x = bounds.left + (((x - bounds.left) % w) + w) % w;
            y = bounds.top + (((y - bounds.top) % h) + h) % h;
        }
        return in.contains(x, y) ? in.at(x, y) : none;
    };
    float const divisor = step.divisor != 0 ? step.divisor : 1;
    for (int y = out.top; y < out.top + out.height; ++y) {
        for (int x = out.left; x < out.left + out.width; ++x) {
            float sum[4] = { 0, 0, 0, 0 };
            for (int row = 0; row < step.rows; ++row) {
                for (int column = 0; column < step.columns; ++column) {
                    // The kernel is laid on the picture turned half way round.
                    float const weight = step.kernel[static_cast<std::size_t>((step.rows - row - 1) * step.columns + (step.columns - column - 1))];
                    if (weight == 0)
                        continue;
                    float const* const p = read(x - step.target_x + column, y - step.target_y + row);
                    if (step.preserve_alpha) {
                        for (int k = 0; k < 3; ++k)
                            sum[k] += p[3] > 0 ? weight * p[k] / p[3] : 0.0f;
                    } else {
                        for (int k = 0; k < 4; ++k)
                            sum[k] += weight * p[k];
                    }
                }
            }
            float* const to = out.at(x, y);
            float const alpha = read(x, y)[3];
            if (step.preserve_alpha) {
                to[3] = alpha;
                for (int k = 0; k < 3; ++k)
                    to[k] = std::clamp(sum[k] / divisor + step.bias, 0.0f, 1.0f) * alpha;
            } else {
                to[3] = std::clamp(sum[3] / divisor + step.bias * alpha, 0.0f, 1.0f);
                for (int k = 0; k < 3; ++k)
                    to[k] = std::clamp(sum[k] / divisor + step.bias * alpha, 0.0f, to[3]);
            }
        }
    }
    return out;
}

PlacedLayer morphed(FilterStep const& step, PlacedLayer const& in, PixelRect const& wanted)
{
    int const rx = whole(step.x_amount);
    int const ry = whole(step.y_amount);
    if (rx < 0 || ry < 0 || (rx == 0 && ry == 0))
        return cut(in, wanted);
    PixelRect const reached = step.dilate ? in.rect().grown(rx, ry) : in.rect();
    // One axis and then the other: the largest of the largest.
    PlacedLayer const rows = cut(in, reached.intersected(wanted.grown(rx, ry)), true);
    if (rows.empty())
        return {};
    auto const pass = [&](PlacedLayer const& from, int along_x, int along_y, int radius) {
        PlacedLayer to = blank(from.rect());
        if (to.empty())
            return to;
        int const length = along_x ? from.width : from.height;
        int const lines = along_x ? from.height : from.width;
        std::vector<int> queue(static_cast<std::size_t>(length) + 1);
        for (int line = 0; line < lines; ++line) {
            for (int k = 0; k < 4; ++k) {
                auto const value = [&](int i) {
                    return from.at(from.left + (along_x ? i : line), from.top + (along_y ? i : line))[k];
                };
                // The window's best value kept at the front of a queue.
                std::size_t head = 0;
                std::size_t tail = 0;
                int next = 0;
                for (int i = 0; i < length; ++i) {
                    for (; next < length && next <= i + radius; ++next) {
                        while (tail > head && (step.dilate ? value(queue[tail - 1]) <= value(next) : value(queue[tail - 1]) >= value(next)))
                            --tail;
                        queue[tail++] = next;
                    }
                    while (tail > head && queue[head] < i - radius)
                        ++head;
                    float best = value(queue[head]);
                    // What lies past the picture is transparent.
                    if (!step.dilate && (i - radius < 0 || i + radius >= length))
                        best = 0;
                    to.at(to.left + (along_x ? i : line), to.top + (along_y ? i : line))[k] = best;
                }
            }
        }
        return to;
    };
    PlacedLayer out = rx > 0 ? pass(rows, 1, 0, rx) : rows;
    if (ry > 0)
        out = pass(out, 0, 1, ry);
    return cut(out, wanted);
}

PlacedLayer lit(FilterStep const& step, PlacedLayer const& in, PixelRect const& wanted)
{
    PlacedLayer out = blank(wanted);
    if (out.empty())
        return out;
    auto const alpha = [&](int x, int y) { return in.contains(x, y) ? static_cast<double>(in.at(x, y)[3]) : 0.0; };
    PixelRect const bounds = step.region.value_or(in.rect());
    FilterStep solid = step;
    solid.opacity = 1;
    solid.color.a = 255;
    float color[4];
    color_of(solid, color);
    using Vector = std::array<double, 3>;
    auto const normal_of = [](Vector v) {
        double const length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (length > 0) {
            for (double& c : v)
                c /= length;
        }
        return v;
    };
    auto const dot = [](Vector const& a, Vector const& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    double const scale = static_cast<double>(step.surface_scale);
    Vector const axis = normal_of({ step.points_at[0] - step.position[0], step.points_at[1] - step.position[1], step.points_at[2] - step.position[2] });
    for (int y = out.top; y < out.top + out.height; ++y) {
        for (int x = out.left; x < out.left + out.width; ++x) {
            // The slope of the alpha as a height, by the Sobel kernel, one
            // sided along the edges of the primitive's region.
            int const l = x > bounds.left ? 1 : 0;
            int const r = x < bounds.right - 1 ? 1 : 0;
            int const t = y > bounds.top ? 1 : 0;
            int const b = y < bounds.bottom - 1 ? 1 : 0;
            double nx = 0;
            double ny = 0;
            double weight_x = 0;
            double weight_y = 0;
            for (int row = -t; row <= b; ++row) {
                double const w = row == 0 ? 2 : 1;
                nx += w * (alpha(x + r, y + row) - alpha(x - l, y + row));
                weight_x += w;
            }
            for (int column = -l; column <= r; ++column) {
                double const w = column == 0 ? 2 : 1;
                ny += w * (alpha(x + column, y + b) - alpha(x + column, y - t));
                weight_y += w;
            }
            Vector const normal = normal_of({ l + r > 0 ? -scale * nx / (weight_x * (l + r)) : 0.0, t + b > 0 ? -scale * ny / (weight_y * (t + b)) : 0.0, 1.0 });
            Vector light = step.position;
            double strength = 1;
            if (step.light != FilterStep::Light::Distant) {
                light = normal_of({ step.position[0] - (x + 0.5), step.position[1] - (y + 0.5), step.position[2] - scale * alpha(x, y) });
                if (step.light == FilterStep::Light::Spot) {
                    double const along = -dot(light, axis);
                    strength = along <= 0 || (step.cone && along < *step.cone) ? 0.0 : std::pow(along, step.focus);
                }
            }
            float* const to = out.at(x, y);
            if (step.specular) {
                Vector const half = normal_of({ light[0], light[1], light[2] + 1 });
                double const amount = static_cast<double>(step.constant) * std::pow(std::max(0.0, dot(normal, half)), static_cast<double>(step.shininess)) * strength;
                for (int k = 0; k < 3; ++k)
                    to[k] = static_cast<float>(std::clamp(amount * static_cast<double>(color[k]), 0.0, 1.0));
                to[3] = std::max({ to[0], to[1], to[2] });
            } else {
                double const amount = static_cast<double>(step.constant) * std::max(0.0, dot(normal, light)) * strength;
                for (int k = 0; k < 3; ++k)
                    to[k] = static_cast<float>(std::clamp(amount * static_cast<double>(color[k]), 0.0, 1.0));
                to[3] = 1;
            }
        }
    }
    return out;
}

PlacedLayer combined(FilterStep const& step, PlacedLayer const& over, PlacedLayer const& under, PixelRect const& wanted)
{
    PlacedLayer out = blank(fills_region(step) ? wanted : over.rect().united(under.rect()).intersected(wanted));
    if (out.empty())
        return out;
    float const none[4] = { 0, 0, 0, 0 };
    canvas::Composite const mode = canvas::composite_by_name(step.mode == "normal" ? "source-over" : step.mode).value_or(canvas::Composite::SourceOver);
    for (int y = out.top; y < out.top + out.height; ++y) {
        for (int x = out.left; x < out.left + out.width; ++x) {
            float const* const s = over.contains(x, y) ? over.at(x, y) : none;
            float const* const d = under.contains(x, y) ? under.at(x, y) : none;
            float* const to = out.at(x, y);
            if (step.kind == FilterStep::Kind::Blend) {
                canvas::composite_premultiplied(mode, s, d, to);
                continue;
            }
            float fs = 1;
            float fd = 1;
            switch (step.op) {
            case FilterStep::Operator::Over: fd = 1 - s[3]; break;
            case FilterStep::Operator::In: fs = d[3]; fd = 0; break;
            case FilterStep::Operator::Out: fs = 1 - d[3]; fd = 0; break;
            case FilterStep::Operator::Atop: fs = d[3]; fd = 1 - s[3]; break;
            case FilterStep::Operator::Xor: fs = 1 - d[3]; fd = 1 - s[3]; break;
            case FilterStep::Operator::Lighter: break;
            case FilterStep::Operator::Arithmetic:
                for (int k = 0; k < 4; ++k)
                    to[k] = std::clamp(step.k[0] * s[k] * d[k] + step.k[1] * s[k] + step.k[2] * d[k] + step.k[3], 0.0f, 1.0f);
                for (int k = 0; k < 3; ++k)
                    to[k] = std::min(to[k], to[3]);
                continue;
            }
            for (int k = 0; k < 4; ++k)
                to[k] = std::min(1.0f, s[k] * fs + d[k] * fd);
        }
    }
    return out;
}

// `over` laid on `under`, source-over.
PlacedLayer laid(PlacedLayer const& over, PlacedLayer const& under, PixelRect const& wanted)
{
    if (under.empty())
        return cut(over, wanted);
    if (over.empty())
        return cut(under, wanted);
    FilterStep plain;
    plain.kind = FilterStep::Kind::Composite;
    return combined(plain, over, under, wanted);
}

// What a step reads of its inputs to make `wanted` of its result.
PixelRect input_needed(FilterStep const& step, PixelRect const& wanted)
{
    switch (step.kind) {
    case FilterStep::Kind::Blur: return wanted.grown(reach_of_blur(step.x_amount), reach_of_blur(step.y_amount));
    case FilterStep::Kind::DropShadow:
        return wanted.united(wanted.moved(-whole(step.dx), -whole(step.dy)).grown(reach_of_blur(step.x_amount), reach_of_blur(step.y_amount)));
    case FilterStep::Kind::Offset: return wanted.moved(-whole(step.dx), -whole(step.dy));
    case FilterStep::Kind::Convolve:
        if (step.edge != FilterStep::Edge::None && step.region)
            return wanted.grown(step.columns, step.rows).united(*step.region);
        return wanted.grown(step.columns, step.rows);
    case FilterStep::Kind::Morphology: return wanted.grown(whole(step.x_amount), whole(step.y_amount));
    case FilterStep::Kind::Displacement:
        return wanted.grown(whole(std::abs(step.x_amount) / 2) + 2, whole(std::abs(step.y_amount) / 2) + 2);
    case FilterStep::Kind::Lighting: return wanted.grown(1, 1);
    case FilterStep::Kind::Tile: {
        PixelRect const tile { whole(step.tile[0]), whole(step.tile[1]), whole(step.tile[0] + step.tile[2]), whole(step.tile[1] + step.tile[3]) };
        return tile;
    }
    default: return wanted;
    }
}

// What each step has to make for the last to make `wanted`; the source's
// share comes after them.
std::vector<PixelRect> needs_of(FilterGraph const& graph, PixelRect const& wanted)
{
    std::vector<PixelRect> needs(graph.size() + 1);
    if (graph.empty()) {
        needs.back() = wanted;
        return needs;
    }
    needs[graph.size() - 1] = wanted;
    for (std::size_t i = graph.size(); i-- > 0;) {
        FilterStep const& step = graph[i];
        if (step.region)
            needs[i] = needs[i].intersected(*step.region);
        if (needs[i].empty())
            continue;
        PixelRect const read = input_needed(step, needs[i]);
        for (int const input : step.inputs) {
            if (input == FilterStep::nothing)
                continue;
            std::size_t const at = input < 0 ? graph.size() : static_cast<std::size_t>(input);
            if (input < 0 || at < i)
                needs[at] = needs[at].united(read);
        }
    }
    return needs;
}

PlacedLayer run(FilterStep const& step, std::vector<PlacedLayer const*> const& inputs, PixelRect const& wanted)
{
    static PlacedLayer const none;
    PlacedLayer const& in = inputs.empty() ? none : *inputs[0];
    PlacedLayer const& second = inputs.size() < 2 ? none : *inputs[1];
    using Kind = FilterStep::Kind;
    switch (step.kind) {
    case Kind::Pass: return cut(in, wanted);
    case Kind::Blur: return step.x_amount <= 0 && step.y_amount <= 0 ? cut(in, wanted) : blurred(in, step.x_amount, step.y_amount, wanted);
    case Kind::Offset: {
        PlacedLayer out = cut(in, wanted.moved(-whole(step.dx), -whole(step.dy)));
        out.left += whole(step.dx);
        out.top += whole(step.dy);
        return out;
    }
    case Kind::DropShadow: {
        PlacedLayer shape = cut(in, wanted.moved(-whole(step.dx), -whole(step.dy)).grown(reach_of_blur(step.x_amount), reach_of_blur(step.y_amount)));
        shape.left += whole(step.dx);
        shape.top += whole(step.dy);
        float color[4];
        color_of(step, color);
        for (std::size_t i = 0; i + 3 < shape.rgba.size(); i += 4) {
            float const a = shape.rgba[i + 3];
            for (std::size_t k = 0; k < 4; ++k)
                shape.rgba[i + k] = color[k] * a;
        }
        // Rounded to what a bitmap would hold, so that a filter's shadow is
        // the same picture as the shape itself drawn there first.
        PlacedLayer shadow = blurred(shape, step.x_amount, step.y_amount, wanted);
        for (float& value : shadow.rgba)
            value = std::floor(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f) / 255.0f;
        return laid(in, shadow, wanted);
    }
    case Kind::ColorMatrix: {
        PlacedLayer out = cut(in, wanted, fills_region(step));
        std::array<float, 20> const& m = step.matrix;
        each_straight(out, [&](float c[4]) {
            float const from[4] = { c[0], c[1], c[2], c[3] };
            for (std::size_t k = 0; k < 4; ++k)
                c[k] = m[k * 5] * from[0] + m[k * 5 + 1] * from[1] + m[k * 5 + 2] * from[2] + m[k * 5 + 3] * from[3] + m[k * 5 + 4];
        });
        return out;
    }
    case Kind::ComponentTransfer: {
        PlacedLayer out = cut(in, wanted, fills_region(step));
        each_straight(out, [&](float c[4]) {
            for (std::size_t k = 0; k < 4; ++k)
                c[k] = step.functions[k].apply(c[k]);
        });
        return out;
    }
    case Kind::Convolve: return convolved(step, in, wanted);
    case Kind::Morphology: return morphed(step, in, wanted);
    case Kind::Lighting: return lit(step, in, wanted);
    case Kind::Flood: {
        PlacedLayer out = blank(wanted);
        float color[4];
        color_of(step, color);
        for (std::size_t i = 0; i < out.rgba.size(); ++i)
            out.rgba[i] = color[i % 4];
        return out;
    }
    case Kind::Turbulence: {
        PlacedLayer out = blank(wanted);
        if (out.empty())
            return out;
        auto const noise = std::make_unique<Noise>(step.seed);
        std::array<double, 6> const& m = step.to_user;
        for (int y = out.top; y < out.top + out.height; ++y) {
            for (int x = out.left; x < out.left + out.width; ++x) {
                double const px = x + 0.5;
                double const py = y + 0.5;
                double const ux = m[0] * px + m[2] * py + m[4];
                double const uy = m[1] * px + m[3] * py + m[5];
                float* const to = out.at(x, y);
                for (int k = 0; k < 4; ++k)
                    to[k] = static_cast<float>(std::clamp(noise->at(k, ux, uy, step), 0.0, 1.0));
                for (int k = 0; k < 3; ++k)
                    to[k] *= to[3];
            }
        }
        return out;
    }
    case Kind::Merge: {
        PlacedLayer out;
        for (PlacedLayer const* const layer : inputs)
            out = laid(*layer, out, wanted);
        return out;
    }
    case Kind::Composite:
    case Kind::Blend: return combined(step, in, second, wanted);
    case Kind::Displacement: {
        PlacedLayer out = blank(wanted);
        for (int y = out.top; y < out.top + out.height; ++y) {
            for (int x = out.left; x < out.left + out.width; ++x) {
                float map[4] = { 0, 0, 0, 0 };
                if (second.contains(x, y)) {
                    float const* const p = second.at(x, y);
                    map[3] = p[3];
                    for (int k = 0; k < 3 && p[3] > 0; ++k)
                        map[k] = p[k] / p[3];
                }
                int const from_x = static_cast<int>(std::floor(x + 0.5 + step.x_amount * (static_cast<double>(map[step.x_channel & 3]) - 0.5)));
                int const from_y = static_cast<int>(std::floor(y + 0.5 + step.y_amount * (static_cast<double>(map[step.y_channel & 3]) - 0.5)));
                if (in.contains(from_x, from_y))
                    std::copy_n(in.at(from_x, from_y), 4, out.at(x, y));
            }
        }
        return out;
    }
    case Kind::Tile: {
        PlacedLayer out = blank(wanted);
        int const left = whole(step.tile[0]);
        int const top = whole(step.tile[1]);
        int const w = whole(step.tile[0] + step.tile[2]) - left;
        int const h = whole(step.tile[1] + step.tile[3]) - top;
        if (w <= 0 || h <= 0)
            return out;
        for (int y = out.top; y < out.top + out.height; ++y) {
            for (int x = out.left; x < out.left + out.width; ++x) {
                int const from_x = left + (((x - left) % w) + w) % w;
                int const from_y = top + (((y - top) % h) + h) % h;
                if (in.contains(from_x, from_y))
                    std::copy_n(in.at(from_x, from_y), 4, out.at(x, y));
            }
        }
        return out;
    }
    }
    return {};
}

}

PixelRect PixelRect::united(PixelRect const& other) const
{
    if (empty())
        return other;
    if (other.empty())
        return *this;
    return { std::min(left, other.left), std::min(top, other.top), std::max(right, other.right), std::max(bottom, other.bottom) };
}

PixelRect PixelRect::intersected(PixelRect const& other) const
{
    PixelRect const out { std::max(left, other.left), std::max(top, other.top), std::min(right, other.right), std::min(bottom, other.bottom) };
    return out.empty() ? PixelRect {} : out;
}

PixelRect PixelRect::grown(int x, int y) const
{
    if (empty())
        return *this;
    return { held(static_cast<std::int64_t>(left) - x), held(static_cast<std::int64_t>(top) - y), held(static_cast<std::int64_t>(right) + x),
        held(static_cast<std::int64_t>(bottom) + y) };
}

PixelRect PixelRect::moved(int x, int y) const
{
    if (empty())
        return *this;
    return { held(static_cast<std::int64_t>(left) + x), held(static_cast<std::int64_t>(top) + y), held(static_cast<std::int64_t>(right) + x),
        held(static_cast<std::int64_t>(bottom) + y) };
}

float TransferFunction::apply(float value) const
{
    float out = value;
    switch (kind) {
    case Kind::Identity: break;
    case Kind::Table: {
        if (table.empty())
            break;
        std::size_t const n = table.size() - 1;
        float const place = std::clamp(value, 0.0f, 1.0f) * static_cast<float>(n);
        std::size_t const k = std::min(n, static_cast<std::size_t>(place));
        out = k >= n ? table[n] : table[k] + (place - static_cast<float>(k)) * (table[k + 1] - table[k]);
        break;
    }
    case Kind::Discrete: {
        if (table.empty())
            break;
        std::size_t const k = static_cast<std::size_t>(std::clamp(value, 0.0f, 1.0f) * static_cast<float>(table.size()));
        out = table[std::min(table.size() - 1, k)];
        break;
    }
    case Kind::Linear: out = slope * value + intercept; break;
    case Kind::Gamma: out = amplitude * std::pow(value, exponent) + offset; break;
    }
    return std::clamp(out, 0.0f, 1.0f);
}

void append_function(FilterGraph& graph, css::FilterFunction const& function, Color current)
{
    using Function = css::FilterFunction::Kind;
    FilterStep step;
    step.inputs = { graph.empty() ? FilterStep::source_graphic : static_cast<int>(graph.size()) - 1 };
    float const amount = function.amount;
    auto const matrix = [&](std::array<float, 9> const& m) {
        step.kind = FilterStep::Kind::ColorMatrix;
        step.matrix = { m[0], m[1], m[2], 0, 0, m[3], m[4], m[5], 0, 0, m[6], m[7], m[8], 0, 0, 0, 0, 0, 1, 0 };
    };
    auto const line = [&](float slope, float intercept) {
        step.kind = FilterStep::Kind::ComponentTransfer;
        for (std::size_t k = 0; k < 3; ++k) {
            step.functions[k].kind = TransferFunction::Kind::Linear;
            step.functions[k].slope = slope;
            step.functions[k].intercept = intercept;
        }
    };
    switch (function.kind) {
    case Function::Blur:
        step.kind = FilterStep::Kind::Blur;
        step.x_amount = step.y_amount = static_cast<double>(amount);
        break;
    case Function::DropShadow:
        step.kind = FilterStep::Kind::DropShadow;
        step.x_amount = step.y_amount = static_cast<double>(amount);
        step.dx = static_cast<double>(function.x);
        step.dy = static_cast<double>(function.y);
        step.color = function.current_color ? current : function.color;
        break;
    case Function::Brightness: line(amount, 0); break;
    case Function::Contrast: line(amount, 0.5f - 0.5f * amount); break;
    case Function::Invert: line(1 - 2 * amount, amount); break;
    case Function::Opacity:
        step.kind = FilterStep::Kind::ComponentTransfer;
        step.functions[3].kind = TransferFunction::Kind::Linear;
        step.functions[3].slope = std::clamp(amount, 0.0f, 1.0f);
        break;
    case Function::Grayscale: {
        float const s = 1 - std::clamp(amount, 0.0f, 1.0f);
        matrix({ 0.2126f + 0.7874f * s, 0.7152f - 0.7152f * s, 0.0722f - 0.0722f * s, 0.2126f - 0.2126f * s, 0.7152f + 0.2848f * s,
            0.0722f - 0.0722f * s, 0.2126f - 0.2126f * s, 0.7152f - 0.7152f * s, 0.0722f + 0.9278f * s });
        break;
    }
    case Function::Sepia: {
        float const s = 1 - std::clamp(amount, 0.0f, 1.0f);
        matrix({ 0.393f + 0.607f * s, 0.769f - 0.769f * s, 0.189f - 0.189f * s, 0.349f - 0.349f * s, 0.686f + 0.314f * s,
            0.168f - 0.168f * s, 0.272f - 0.272f * s, 0.534f - 0.534f * s, 0.131f + 0.869f * s });
        break;
    }
    case Function::Saturate:
        step.kind = FilterStep::Kind::ColorMatrix;
        step.matrix = saturate_matrix(amount);
        break;
    case Function::HueRotate:
        step.kind = FilterStep::Kind::ColorMatrix;
        step.matrix = hue_rotate_matrix(amount);
        break;
    case Function::Reference: return;
    }
    graph.push_back(std::move(step));
}

std::array<float, 20> saturate_matrix(float s)
{
    return { 0.213f + 0.787f * s, 0.715f - 0.715f * s, 0.072f - 0.072f * s, 0, 0, 0.213f - 0.213f * s, 0.715f + 0.285f * s,
        0.072f - 0.072f * s, 0, 0, 0.213f - 0.213f * s, 0.715f - 0.715f * s, 0.072f + 0.928f * s, 0, 0, 0, 0, 0, 1, 0 };
}

std::array<float, 20> hue_rotate_matrix(float degrees)
{
    canvas::SineCosine const turn = canvas::sine_cosine(static_cast<double>(degrees) * 3.14159265358979323846 / 180.0);
    auto const c = static_cast<float>(turn.cosine);
    auto const s = static_cast<float>(turn.sine);
    return { 0.213f + c * 0.787f - s * 0.213f, 0.715f - c * 0.715f - s * 0.715f, 0.072f - c * 0.072f + s * 0.928f, 0, 0,
        0.213f - c * 0.213f + s * 0.143f, 0.715f + c * 0.285f + s * 0.140f, 0.072f - c * 0.072f - s * 0.283f, 0, 0,
        0.213f - c * 0.213f - s * 0.787f, 0.715f - c * 0.715f + s * 0.715f, 0.072f + c * 0.928f + s * 0.072f, 0, 0, 0, 0, 0, 1, 0 };
}

std::array<float, 20> luminance_to_alpha_matrix()
{
    return { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0.2126f, 0.7152f, 0.0722f, 0, 0 };
}

PixelRect source_needed(FilterGraph const& graph, PixelRect const& wanted) { return needs_of(graph, wanted).back(); }

PlacedLayer apply_graph(FilterGraph const& graph, PlacedLayer source, PixelRect const& wanted)
{
    if (graph.empty())
        return cut(source, wanted);
    std::vector<PixelRect> const needs = needs_of(graph, wanted);
    std::vector<PlacedLayer> results(graph.size());
    PlacedLayer alpha;
    PlacedLayer const none;
    // The last step to read each result, after which it is let go.
    std::vector<std::size_t> last_read(graph.size(), 0);
    for (std::size_t i = 0; i < graph.size(); ++i) {
        for (int const input : graph[i].inputs) {
            if (input >= 0 && static_cast<std::size_t>(input) < i)
                last_read[static_cast<std::size_t>(input)] = i;
        }
    }
    for (std::size_t i = 0; i < graph.size(); ++i) {
        FilterStep const& step = graph[i];
        if (!needs[i].empty()) {
            std::vector<PlacedLayer const*> inputs;
            std::vector<PlacedLayer> converted;
            converted.reserve(step.inputs.size());
            for (int const input : step.inputs) {
                PlacedLayer const* layer = &none;
                if (input == FilterStep::source_graphic) {
                    layer = &source;
                } else if (input == FilterStep::source_alpha) {
                    if (alpha.empty() && !source.empty()) {
                        alpha = source;
                        for (std::size_t p = 0; p + 3 < alpha.rgba.size(); p += 4)
                            alpha.rgba[p] = alpha.rgba[p + 1] = alpha.rgba[p + 2] = 0;
                    }
                    layer = &alpha;
                } else if (input >= 0 && static_cast<std::size_t>(input) < i) {
                    layer = &results[static_cast<std::size_t>(input)];
                }
                if (step.linear && !layer->empty()) {
                    converted.push_back(*layer);
                    convert(converted.back(), to_linear);
                    layer = &converted.back();
                }
                inputs.push_back(layer);
            }
            results[i] = run(step, inputs, needs[i]);
            if (step.linear)
                convert(results[i], from_linear);
        }
        for (int const input : step.inputs) {
            if (input >= 0 && static_cast<std::size_t>(input) < i && last_read[static_cast<std::size_t>(input)] == i)
                results[static_cast<std::size_t>(input)] = {};
        }
    }
    return std::move(results.back());
}

FilterGraph transformed(FilterGraph graph, double a, double b, double c, double d)
{
    if (a == 1 && b == 0 && c == 0 && d == 1)
        return graph;
    for (FilterStep& step : graph) {
        double const dx = a * step.dx + c * step.dy;
        double const dy = b * step.dx + d * step.dy;
        step.dx = dx;
        step.dy = dy;
        if (step.kind == FilterStep::Kind::Blur || step.kind == FilterStep::Kind::DropShadow || step.kind == FilterStep::Kind::Morphology) {
            // How far the deviations reach along each of the picture's axes.
            double const x = std::sqrt(a * a * step.x_amount * step.x_amount + c * c * step.y_amount * step.y_amount);
            double const y = std::sqrt(b * b * step.x_amount * step.x_amount + d * d * step.y_amount * step.y_amount);
            step.x_amount = x;
            step.y_amount = y;
        }
        if (step.kind == FilterStep::Kind::Turbulence) {
            double const det = a * d - b * c;
            if (det != 0)
                step.to_user = { d / det, -b / det, -c / det, a / det, 0, 0 };
        }
    }
    return graph;
}

}
