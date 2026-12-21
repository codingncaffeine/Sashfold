// raster_bench: what playing a page's display list costs each way.
//
//   raster_bench <page.html> [--width N] [--height N] [--runs N] [--any-device]
//
// The page is laid out at the width (3840 unless given), the top `height`
// rows of it (2160) are recorded as a display list, and the list is played
// by the software player and by the rasterizer on the GPU, `runs` times
// each (9): the median of each is printed, the GPU's first play apart, for
// that one fills the caches the others draw from. The page is read as it
// is written — no scripts are run and nothing is fetched — which is enough
// to weigh the two players against one another on the same list.
//
// The GPU is the one a window would draw with; --any-device lets a CPU
// implementation of Vulkan stand in where there is no other.

#include "core/Bitmap.h"
#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "layout/Layout.h"
#include "paint/DisplayList.h"
#include "paint/Painter.h"

#ifdef SASHFOLD_VULKAN
#include "gpu/raster/Rasterizer.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

using namespace sashfold;

namespace {

double median(std::vector<double> values)
{
    if (values.empty())
        return 0;
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

template<typename Work>
double milliseconds(Work const& work)
{
    auto const started = std::chrono::steady_clock::now();
    work();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
}

}

int main(int argc, char** argv)
{
    std::string path;
    int width = 3840;
    int height = 2160;
    int runs = 9;
    [[maybe_unused]] bool any_device = false; // read only where Vulkan is opened
    for (int i = 1; i < argc; ++i) {
        std::string const arg = argv[i];
        auto const number = [&](int& into) {
            if (i + 1 < argc)
                into = std::max(1, std::atoi(argv[++i]));
        };
        if (arg == "--width")
            number(width);
        else if (arg == "--height")
            number(height);
        else if (arg == "--runs")
            number(runs);
        else if (arg == "--any-device")
            any_device = true;
        else
            path = arg;
    }
    if (path.empty()) {
        std::cerr << "usage: " << argv[0] << " <page.html> [--width N] [--height N] [--runs N] [--any-device]\n";
        return 2;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        std::cerr << "cannot read " << path << "\n";
        return 2;
    }
    std::string const source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    std::unique_ptr<dom::Document> const document = html::parse_document(source);
    css::StyleMap const styles = css::resolve_styles(*document, css::collect_stylesheets(*document, nullptr, {}), {});
    layout::LayoutResult const page = layout::layout_document(*document, styles, static_cast<float>(width));

    paint::DisplayList list;
    std::vector<double> record;
    for (int run = 0; run < runs; ++run)
        record.push_back(milliseconds([&] { list = paint::record_page(width, height, std::nullopt, page); }));
    std::cout << path << " at " << width << "x" << height << ": " << list.items.size() << " items, " << list.runs.size() << " runs, "
              << list.groups.size() << " groups\n";
    std::cout << "recorded in " << median(record) << " ms\n";

    Bitmap canvas(width, height, page.canvas_background);
    std::vector<double> software;
    for (int run = 0; run < runs; ++run)
        software.push_back(milliseconds([&] { paint::play(list, canvas); }));
    std::cout << "played by the software player in " << median(software) << " ms\n";

#ifdef SASHFOLD_VULKAN
    std::string error;
    gpu::vulkan::DeviceWish wish;
    wish.software_too = any_device;
    std::unique_ptr<gpu::vulkan::Device> const device = gpu::vulkan::Device::open(wish, error);
    if (!device) {
        std::cout << "no GPU (" << error << ")\n";
        return 0;
    }
    std::unique_ptr<gpu::raster::Rasterizer> const rasterizer = gpu::raster::Rasterizer::create(*device, error);
    gpu::raster::Rasterizer::Picture* const picture = rasterizer ? rasterizer->make_picture(width, height) : nullptr;
    if (!picture) {
        std::cout << "the rasterizer would not start on " << device->name() << " (" << (rasterizer ? rasterizer->error() : error) << ")\n";
        return 1;
    }
    std::vector<double> gpu_plays;
    double first = 0;
    for (int run = 0; run <= runs; ++run) {
        double const took = milliseconds([&] {
            if (!rasterizer->play(list, *picture))
                std::cout << "the GPU would not: " << rasterizer->error() << "\n";
        });
        if (run == 0)
            first = took;
        else
            gpu_plays.push_back(took);
    }
    gpu::raster::Rasterizer::Counts const& counts = rasterizer->counts();
    std::uint64_t drawn = 0;
    std::uint64_t kept = 0;
    std::uint64_t in_software = 0;
    std::uint64_t read_back = 0;
    for (std::size_t kind = 0; kind < gpu::raster::Rasterizer::kinds; ++kind) {
        drawn += counts.drawn[kind];
        kept += counts.kept[kind];
        in_software += counts.software[kind];
        read_back += counts.read_back[kind];
    }
    std::uint64_t const plays = counts.plays ? counts.plays : 1;
    std::cout << "played on " << device->name() << (device->is_software() ? " (a CPU implementation)" : "") << " in " << median(gpu_plays)
              << " ms, " << first << " ms the first time\n";
    std::cout << "  a play: " << drawn / plays << " items drawn by the GPU, " << kept / plays << " from kept pictures, " << in_software / plays
              << " by the software player, " << read_back / plays << " over what was read back; " << counts.texture_bytes / (1024 * 1024)
              << " MB of pictures held\n";
    rasterizer->destroy_picture(picture);
#else
    std::cout << "the display list is drawn on the GPU through Vulkan on Linux alone\n";
#endif
    return 0;
}
