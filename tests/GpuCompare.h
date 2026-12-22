#pragma once

// The display list's two players held to one another over whole pages: a
// page painted in software is recorded again and played on the GPU, and the
// two pictures are compared pixel by pixel.
//
// SASHFOLD_GPU_COMPARE=<file> turns it on in the runners that include this
// (the WPT reference tests, the fixtures' reference tests): a line is added
// to the file for every page painted,
//
//   <page> <width>x<height> <greatest difference> <pixels past the tolerance> <kinds at fault>
//
// The pictures are compared with their colors premultiplied, as the GPU
// holds them, and a pixel is past the tolerance when any channel differs by
// more than 2. For a page with any such pixel the kinds of item at fault
// are found by playing the list again with one kind after another left to
// the software player: a kind whose leaving makes the page agree is named
// (by its number in DisplayList::Kind); `-` when no single kind does, `!`
// when the page disagrees with every kind left to the software player.
//
// The device is whatever Vulkan gives, a CPU implementation included; with
// none every line says `no-device`.

#include "core/Bitmap.h"
#include "core/Png.h"
#include "layout/Layout.h"
#include "paint/DisplayList.h"
#include "paint/Painter.h"

#if defined(SASHFOLD_VULKAN) || defined(SASHFOLD_METAL)
#include "gpu/raster/Rasterizer.h"
#endif

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>

namespace sashfold::test {

class GpuCompare {
public:
    // Null unless SASHFOLD_GPU_COMPARE names a file.
    static GpuCompare* instance()
    {
        static std::unique_ptr<GpuCompare> const one = [] {
            char const* const path = std::getenv("SASHFOLD_GPU_COMPARE");
            return path && *path ? std::unique_ptr<GpuCompare>(new GpuCompare(path)) : nullptr;
        }();
        return one.get();
    }

    // When the runner ends, how the items of every page went, a line for a
    // kind of item (its number in DisplayList::Kind), is added to
    // <file>.ways: drawn by the GPU, drawn from a kept picture, played by
    // the software player, and the same over what was read back.
    ~GpuCompare()
    {
#if defined(SASHFOLD_VULKAN) || defined(SASHFOLD_METAL)
        if (!m_rasterizer)
            return;
        std::ofstream out(m_path + ".ways", std::ios::app);
        gpu::raster::Rasterizer::Counts const& counts = m_rasterizer->counts();
        for (std::size_t kind = 0; kind < gpu::raster::Rasterizer::kinds; ++kind) {
            if (counts.drawn[kind] + counts.kept[kind] + counts.software[kind] + counts.read_back[kind] != 0)
                out << kind << "\t" << counts.drawn[kind] << "\t" << counts.kept[kind] << "\t" << counts.software[kind] << "\t"
                    << counts.read_back[kind] << "\n";
        }
#endif
    }

    struct Difference {
        int greatest = 0;
        long past = 0;
    };

    // How far two pictures of one size are apart once both are premultiplied;
    // `second` already is.
    static Difference difference(Bitmap const& straight, Bitmap const& premultiplied)
    {
        Difference found;
        if (straight.width() != premultiplied.width() || straight.height() != premultiplied.height()) {
            found.greatest = 256;
            found.past = static_cast<long>(straight.width()) * straight.height();
            return found;
        }
        std::vector<std::uint8_t> const& p = straight.pixels();
        std::vector<std::uint8_t> const& q = premultiplied.pixels();
        for (std::size_t i = 0; i < p.size(); i += 4) {
            unsigned const a = p[i + 3];
            int worst = std::abs(static_cast<int>(a) - static_cast<int>(q[i + 3]));
            for (std::size_t c = 0; c < 3; ++c) {
                int const value = static_cast<int>((p[i + c] * a + 127u) / 255u);
                worst = std::max(worst, std::abs(value - static_cast<int>(q[i + c])));
            }
            found.greatest = std::max(found.greatest, worst);
            if (worst > 2)
                ++found.past;
        }
        return found;
    }

    // `painted` is the page as its runner painted it: its size is the
    // size compared at.
    void compare(std::string const& name, layout::LayoutResult const& page, layout::BackgroundImages const* backgrounds,
        Bitmap const& painted)
    {
        std::ofstream out(m_path, std::ios::app);
#if defined(SASHFOLD_VULKAN) || defined(SASHFOLD_METAL)
        if (!m_rasterizer) {
            out << name << "\t" << painted.width() << "x" << painted.height() << "\tno-device\n";
            return;
        }
        paint::DisplayList const list = paint::record_page(painted.width(), painted.height(), std::nullopt, page, 0, 0, backgrounds);
        // Both players begin with a picture of nothing: the GPU's does, and
        // a page whose canvas is not opaque shows what it was painted over.
        Bitmap software(painted.width(), painted.height(), Color::rgba(0, 0, 0, 0));
        paint::play(list, software);
        gpu::raster::Rasterizer::Picture* const picture = m_rasterizer->make_picture(software.width(), software.height());
        Bitmap drawn(1, 1);
        if (!picture || !m_rasterizer->play(list, *picture) || !m_rasterizer->read_back(*picture, drawn)) {
            out << name << "\t" << software.width() << "x" << software.height() << "\tfailed: " << m_rasterizer->error() << "\n";
            if (picture)
                m_rasterizer->destroy_picture(picture);
            return;
        }
        Difference const found = difference(software, drawn);
        std::string fault;
        // SASHFOLD_GPU_COMPARE_DUMP=<folder>: the two pictures of a page
        // that disagrees, as PNG files, the GPU's as it holds it.
        if (char const* const folder = std::getenv("SASHFOLD_GPU_COMPARE_DUMP"); folder && found.past > 0) {
            std::string file = name;
            std::replace(file.begin(), file.end(), '/', '_');
            write_png(std::string(folder) + "/" + file + ".software.png", software);
            write_png(std::string(folder) + "/" + file + ".gpu.png", drawn);
        }
        if (found.past > 0) {
            // One kind after another left to the software player.
            std::uint32_t present = 0;
            for (paint::DisplayList::Item const& item : list.items)
                present |= 1u << static_cast<unsigned>(item.kind);
            for (unsigned kind = 0; kind < gpu::raster::Rasterizer::kinds; ++kind) {
                if ((present >> kind & 1u) == 0)
                    continue;
                gpu::raster::Rasterizer::Options options;
                options.in_software = 1u << kind;
                if (m_rasterizer->play(list, *picture, Rect { 0, 0, list.width, list.height }, options) && m_rasterizer->read_back(*picture, drawn)
                    && difference(software, drawn).past == 0)
                    fault += (fault.empty() ? "" : ",") + std::to_string(kind);
            }
            if (fault.empty()) {
                gpu::raster::Rasterizer::Options options;
                options.in_software = ~0u;
                bool const all = m_rasterizer->play(list, *picture, Rect { 0, 0, list.width, list.height }, options)
                    && m_rasterizer->read_back(*picture, drawn) && difference(software, drawn).past == 0;
                fault = all ? "-" : "!";
            }
        }
        m_rasterizer->destroy_picture(picture);
        out << name << "\t" << software.width() << "x" << software.height() << "\t" << found.greatest << "\t" << found.past << "\t"
            << (fault.empty() ? "." : fault) << "\n";
#else
        static_cast<void>(page);
        static_cast<void>(backgrounds);
        out << name << "\t" << painted.width() << "x" << painted.height() << "\tno-device\n";
#endif
    }

private:
    explicit GpuCompare(std::string path)
        : m_path(std::move(path))
    {
#if defined(SASHFOLD_VULKAN) || defined(SASHFOLD_METAL)
        std::string error;
#if defined(SASHFOLD_METAL)
        m_device = gpu::metal::Device::open(error);
#else
        gpu::vulkan::DeviceWish wish;
        wish.software_too = true;
        m_device = gpu::vulkan::Device::open(wish, error);
#endif
        if (m_device)
            m_rasterizer = gpu::raster::Rasterizer::create(*m_device, error);
#endif
    }

    std::string m_path;
#if defined(SASHFOLD_VULKAN) || defined(SASHFOLD_METAL)
    std::unique_ptr<gpu::raster::Device> m_device;
    std::unique_ptr<gpu::raster::Rasterizer> m_rasterizer;
#endif
};

}
