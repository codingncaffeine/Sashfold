#include "paint/Blur.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace sashfold::paint {

namespace {

// One box blur along a line: pixel i averages [i - offset, i - offset + size).
void box_blur_line(std::vector<float>& line, std::vector<float>& scratch, int size, int offset)
{
    int const n = static_cast<int>(line.size());
    if (size <= 1 || n == 0)
        return;
    scratch.assign(line.size(), 0);
    double sum = 0;
    int const first = -offset;
    for (int j = first; j < first + size; ++j)
        sum += (j >= 0 && j < n) ? static_cast<double>(line[static_cast<std::size_t>(j)]) : 0.0;
    for (int i = 0; i < n; ++i) {
        scratch[static_cast<std::size_t>(i)] = static_cast<float>(sum / size);
        int const leaving = i - offset;
        int const entering = i - offset + size;
        if (leaving >= 0 && leaving < n)
            sum -= static_cast<double>(line[static_cast<std::size_t>(leaving)]);
        if (entering >= 0 && entering < n)
            sum += static_cast<double>(line[static_cast<std::size_t>(entering)]);
    }
    line.swap(scratch);
}

}

void gaussian_line(std::vector<float>& line, std::vector<float>& scratch, double sigma)
{
    int const d = static_cast<int>(std::floor(sigma * 3 * 2.5066282746310002 / 4 + 0.5));
    if (d <= 1)
        return;
    if (d % 2 == 1) {
        for (int pass = 0; pass < 3; ++pass)
            box_blur_line(line, scratch, d, d / 2);
    } else {
        box_blur_line(line, scratch, d, d / 2);
        box_blur_line(line, scratch, d, d / 2 - 1);
        box_blur_line(line, scratch, d + 1, d / 2);
    }
}

namespace {

// The three box blurs gaussian_line makes along a line, as sizes and offsets.
struct BoxPasses {
    int count = 0;
    int size[3] = { 0, 0, 0 };
    int offset[3] = { 0, 0, 0 };
};

BoxPasses passes_for(double sigma)
{
    int const d = static_cast<int>(std::floor(sigma * 3 * 2.5066282746310002 / 4 + 0.5));
    if (d <= 1)
        return {};
    if (d % 2 == 1)
        return { 3, { d, d, d }, { d / 2, d / 2, d / 2 } };
    return { 3, { d, d, d + 1 }, { d / 2, d / 2 - 1, d / 2 } };
}

// box_blur_line from one row into another, its sums made in the same order.
void box_row(float const* in, float* out, int n, int size, int offset)
{
    double sum = 0;
    int const first = -offset;
    for (int j = std::max(0, first); j < std::min(n, first + size); ++j)
        sum += static_cast<double>(in[j]);
    for (int i = 0; i < n; ++i) {
        out[i] = static_cast<float>(sum / size);
        int const leaving = i - offset;
        int const entering = i - offset + size;
        if (leaving >= 0 && leaving < n)
            sum -= static_cast<double>(in[leaving]);
        if (entering >= 0 && entering < n)
            sum += static_cast<double>(in[entering]);
    }
}

// box_blur_line down every column at once: each column's sum is made as
// that line's would be, a row at a time, so the plane is read in the order
// it lies in memory.
void box_columns(float const* in, float* out, int width, int height, int size, int offset, std::vector<double>& sums)
{
    std::size_t const w = static_cast<std::size_t>(width);
    sums.assign(w, 0.0);
    int const first = -offset;
    for (int j = std::max(0, first); j < std::min(height, first + size); ++j) {
        float const* const row = in + static_cast<std::size_t>(j) * w;
        for (std::size_t x = 0; x < w; ++x)
            sums[x] += static_cast<double>(row[x]);
    }
    for (int i = 0; i < height; ++i) {
        float* const to = out + static_cast<std::size_t>(i) * w;
        for (std::size_t x = 0; x < w; ++x)
            to[x] = static_cast<float>(sums[x] / size);
        int const leaving = i - offset;
        int const entering = i - offset + size;
        if (leaving >= 0 && leaving < height) {
            float const* const row = in + static_cast<std::size_t>(leaving) * w;
            for (std::size_t x = 0; x < w; ++x)
                sums[x] -= static_cast<double>(row[x]);
        }
        if (entering >= 0 && entering < height) {
            float const* const row = in + static_cast<std::size_t>(entering) * w;
            for (std::size_t x = 0; x < w; ++x)
                sums[x] += static_cast<double>(row[x]);
        }
    }
}

}

// gaussian_line along every row and then every column, value for value:
// the rows each through two lines of working room, the columns all at once.
void gaussian_plane(std::vector<float>& plane, int width, int height, double sigma)
{
    gaussian_plane(plane, width, height, sigma, sigma);
}

void gaussian_plane(std::vector<float>& plane, int width, int height, double sigma_x, double sigma_y)
{
    if (width <= 0 || height <= 0)
        return;
    BoxPasses const across = sigma_x > 0 ? passes_for(sigma_x) : BoxPasses {};
    BoxPasses const down = sigma_y > 0 ? passes_for(sigma_y) : BoxPasses {};
    std::size_t const w = static_cast<std::size_t>(width);
    std::size_t const count = w * static_cast<std::size_t>(height);
    if (across.count != 0) {
        std::vector<float> one(w);
        std::vector<float> two(w);
        for (int y = 0; y < height; ++y) {
            float* const row = plane.data() + static_cast<std::size_t>(y) * w;
            box_row(row, one.data(), width, across.size[0], across.offset[0]);
            box_row(one.data(), two.data(), width, across.size[1], across.offset[1]);
            box_row(two.data(), row, width, across.size[2], across.offset[2]);
        }
    }
    if (down.count == 0)
        return;
    std::vector<float> other(count);
    std::vector<double> sums;
    box_columns(plane.data(), other.data(), width, height, down.size[0], down.offset[0], sums);
    box_columns(other.data(), plane.data(), width, height, down.size[1], down.offset[1], sums);
    box_columns(plane.data(), other.data(), width, height, down.size[2], down.offset[2], sums);
    std::copy(other.begin(), other.end(), plane.begin());
}

}
