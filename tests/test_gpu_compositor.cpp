#include "Test.h"

#include "gpu/MadePictures.h"
#include "gpu/FramePlan.h"
#include "gpu/Shaders.h"

#ifdef SASHFOLD_VULKAN
#include "gpu/raster/VulkanPagePainter.h"
#include "gpu/vulkan/Compositor.h"
#include "gpu/vulkan/TakenPicture.h"
#include "ui/PageDrawn.h"
#include <unistd.h>
#endif

#include "media/FrameDecoder.h"
#include "media/WebM.h"
#include "media/Yuv.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

// A frame as a list of layers: the software compositor's bytes, the
// shaders as well-formed SPIR-V, and the compositor on the GPU held to the
// software one — every pixel of every frame, a scroll that sends the GPU
// no picture, a picture painted on again in place sending only its changed
// part, a dead picture's texture let go, and a target exported as a dmabuf.
//
// The GPU half runs on whatever Vulkan device the machine has, a CPU
// implementation included; with none it says so and is not run, unless
// SASHFOLD_REQUIRE_GPU=1 makes that a failure (CI installs one).

using namespace sashfold;

namespace {

// A picture with something different in every pixel, translucent when
// asked: what a misplaced or flipped copy cannot reproduce.
std::shared_ptr<Bitmap> pattern(int width, int height, unsigned seed, bool translucent)
{
    auto picture = std::make_shared<Bitmap>(width, height, Color::rgba(0, 0, 0, 0));
    std::span<std::uint8_t> const pixels = picture->writable_pixels();
    unsigned state = seed * 2654435761u + 12345u;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            state = state * 1664525u + 1013904223u;
            std::size_t const at = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)) * 4u;
            pixels[at + 0] = static_cast<std::uint8_t>((state >> 8) ^ static_cast<unsigned>(x));
            pixels[at + 1] = static_cast<std::uint8_t>((state >> 16) ^ static_cast<unsigned>(y));
            pixels[at + 2] = static_cast<std::uint8_t>(state >> 24);
            pixels[at + 3] = translucent ? static_cast<std::uint8_t>((x * 7 + y * 13) & 0xff) : 255;
        }
    }
    return picture;
}

gpu::Layer picture_layer(std::shared_ptr<Bitmap const> picture, int x, int y, Rect clip, bool blend)
{
    gpu::Layer layer;
    layer.picture = std::move(picture);
    layer.x = x;
    layer.y = y;
    layer.clip = clip;
    layer.blend = blend;
    return layer;
}

void test_software_compose()
{
    auto const back = pattern(40, 30, 1, false);
    gpu::FramePlan plan;
    plan.width = 64;
    plan.height = 48;
    plan.background = Color::rgb(10, 20, 30);
    plan.layers.push_back(picture_layer(back, 8, 4, Rect { 0, 0, 64, 48 }, false));
    gpu::Layer fill;
    fill.clip = Rect { 50, 40, 10, 5 };
    fill.color = Color::rgb(200, 100, 50);
    plan.layers.push_back(fill);
    Bitmap frame(1, 1);
    gpu::compose(plan, frame);
    CHECK_EQ(frame.width(), 64);
    CHECK_EQ(frame.height(), 48);
    CHECK(frame.pixel(0, 0) == Color::rgb(10, 20, 30));
    CHECK(frame.pixel(8, 4) == back->pixel(0, 0));
    CHECK(frame.pixel(47, 33) == back->pixel(39, 29));
    CHECK(frame.pixel(48, 33) == Color::rgb(10, 20, 30));
    CHECK(frame.pixel(55, 42) == Color::rgb(200, 100, 50));
    // A clip keeps a layer to its part of the frame.
    plan.layers[0].clip = Rect { 10, 10, 5, 5 };
    gpu::compose(plan, frame);
    CHECK(frame.pixel(8, 4) == Color::rgb(10, 20, 30));
    CHECK(frame.pixel(10, 10) == back->pixel(2, 6));
    CHECK(frame.pixel(15, 10) == Color::rgb(10, 20, 30));
}

// A module's words: the magic number, and instructions whose lengths lead
// from the header exactly to the end, with ids under the bound the header
// names.
void check_module(std::vector<std::uint32_t> const& words, char const* name)
{
    CHECK(words.size() > 5);
    if (words.size() <= 5)
        return;
    CHECK_EQ(words[0], 0x07230203u);
    std::size_t at = 5;
    bool entry = false;
    while (at < words.size()) {
        std::uint32_t const length = words[at] >> 16;
        std::uint32_t const op = words[at] & 0xffff;
        if (length == 0 || at + length > words.size()) {
            test::fail(std::string(name) + ": an instruction runs past the module", __FILE__, __LINE__);
            return;
        }
        entry = entry || op == 15;
        at += length;
    }
    CHECK_EQ(at, words.size());
    CHECK(entry);
}

void test_shaders()
{
    check_module(gpu::quad_vertex_shader(), "vertex");
    check_module(gpu::picture_fragment_shader(), "picture");
    check_module(gpu::fill_fragment_shader(), "fill");
    check_module(gpu::yuv_fragment_shader(), "decoded video");
    check_module(gpu::plane_vertex_shader(), "plane vertex");
    check_module(gpu::plane_fragment_shader(), "plane");
}

// A picture drawn as a plane in software: moved by a whole number of pixels
// it is the picture laid over the frame; turned a quarter it is the picture
// turned; at half opacity it is halfway to what was under it; and its edge,
// turned off the pixel grid, is smooth.
void test_software_planes()
{
    auto picture = std::make_shared<Bitmap>(4, 2, Color::rgb(200, 100, 50));
    picture->set_pixel(0, 0, Color::rgb(10, 250, 10));
    auto const plan_with = [&](std::array<double, 9> const& transform, float opacity) {
        gpu::FramePlan plan;
        plan.width = 16;
        plan.height = 12;
        plan.background = Color::rgb(0, 0, 0);
        gpu::Layer layer;
        layer.picture = picture;
        layer.transform = transform;
        layer.opacity = opacity;
        layer.clip = Rect { 0, 0, 16, 12 };
        plan.layers.push_back(std::move(layer));
        return plan;
    };
    Bitmap frame(1, 1);
    gpu::compose(plan_with({ 1, 0, 5, 0, 1, 3, 0, 0, 1 }, 1), frame);
    CHECK(frame.pixel(5, 3) == Color::rgb(10, 250, 10));
    CHECK(frame.pixel(8, 4) == Color::rgb(200, 100, 50));
    CHECK(frame.pixel(4, 3) == Color::rgb(0, 0, 0));
    CHECK(frame.pixel(9, 3) == Color::rgb(0, 0, 0));
    // A quarter turn clockwise about the frame's (8, 2): the picture's
    // (x, y) goes to (8 - y, 2 + x), so its first pixel is at (7, 2).
    gpu::compose(plan_with({ 0, -1, 8, 1, 0, 2, 0, 0, 1 }, 1), frame);
    CHECK(frame.pixel(7, 2) == Color::rgb(10, 250, 10));
    CHECK(frame.pixel(6, 5) == Color::rgb(200, 100, 50));
    CHECK(frame.pixel(8, 3) == Color::rgb(0, 0, 0));
    gpu::compose(plan_with({ 1, 0, 5, 0, 1, 3, 0, 0, 1 }, 0.5f), frame);
    CHECK(frame.pixel(8, 4) == Color::rgb(100, 50, 25));
    // Half a pixel to the right: the edge pixels are half the picture.
    gpu::compose(plan_with({ 1, 0, 5.5, 0, 1, 3, 0, 0, 1 }, 1), frame);
    CHECK(frame.pixel(9, 4) == Color::rgb(100, 50, 25));
    CHECK(frame.pixel(7, 4) == Color::rgb(200, 100, 50));
    // Enlarged four times it fades towards its edges, unless they are to be
    // solid: then its last column is its own color, and the clip cuts it.
    gpu::FramePlan enlarged = plan_with({ 4, 0, 0, 0, 4, 0, 0, 0, 1 }, 1);
    gpu::compose(enlarged, frame);
    CHECK(frame.pixel(15, 5).r < 160);
    enlarged.layers[0].solid_edges = true;
    enlarged.layers[0].clip = Rect { 0, 0, 16, 8 };
    gpu::compose(enlarged, frame);
    CHECK(frame.pixel(15, 5) == Color::rgb(200, 100, 50));
    CHECK(frame.pixel(0, 0) == Color::rgb(10, 250, 10));
    CHECK(frame.pixel(15, 7) == Color::rgb(200, 100, 50));
    CHECK(frame.pixel(15, 8) == Color::rgb(0, 0, 0));
}

#ifdef SASHFOLD_VULKAN

// How far the GPU's frame is from the software one: the greatest difference
// of any channel of any pixel, alpha left out (a frame is opaque).
int greatest_difference(Bitmap const& a, Bitmap const& b)
{
    if (a.width() != b.width() || a.height() != b.height())
        return 256;
    int greatest = 0;
    PixelView const p = a.pixels();
    PixelView const q = b.pixels();
    for (std::size_t i = 0; i < p.size(); i += 4) {
        for (std::size_t c = 0; c < 3; ++c)
            greatest = std::max(greatest, std::abs(static_cast<int>(p[i + c]) - static_cast<int>(q[i + c])));
    }
    return greatest;
}

void test_gpu()
{
    char const* const required = std::getenv("SASHFOLD_REQUIRE_GPU");
    std::string error;
    gpu::vulkan::DeviceWish wish;
    wish.software_too = true;
    std::unique_ptr<gpu::vulkan::Device> device = gpu::vulkan::Device::open(wish, error);
    if (!device) {
        std::cout << "no Vulkan device (" << error << "): the compositor on the GPU is not run\n";
        if (required && std::strcmp(required, "1") == 0)
            test::fail("SASHFOLD_REQUIRE_GPU=1 and no Vulkan device: " + error, __FILE__, __LINE__);
        return;
    }
    std::cout << "the compositor on " << device->name() << (device->is_software() ? " (a CPU implementation)" : "") << "\n";
    std::unique_ptr<gpu::vulkan::Compositor> compositor = gpu::vulkan::Compositor::create(std::move(device), error);
    CHECK(compositor != nullptr);
    if (!compositor) {
        std::cerr << error << "\n";
        return;
    }
    int const width = 320;
    int const height = 200;
    gpu::vulkan::Compositor::Target* const target = compositor->make_target(width, height);
    CHECK(target != nullptr);
    if (!target) {
        std::cerr << compositor->error() << "\n";
        return;
    }
    auto const held = [&](gpu::FramePlan const& plan, int tolerance, char const* what) {
        Bitmap software(1, 1);
        gpu::compose(plan, software);
        Bitmap from_gpu(1, 1);
        bool const drawn = compositor->render(plan, *target) && compositor->read_back(*target, from_gpu);
        if (!drawn) {
            test::fail(std::string(what) + ": " + compositor->error(), __FILE__, __LINE__);
            return;
        }
        int const apart = greatest_difference(software, from_gpu);
        ++test::g_checks;
        if (apart > tolerance)
            test::fail(std::string(what) + ": the GPU's frame is " + std::to_string(apart) + " from the software one, over " + std::to_string(tolerance),
                __FILE__, __LINE__);
    };

    // A page in bands under a fixed layer and the shell's own frame, as the
    // window's plan has them.
    std::vector<std::shared_ptr<Bitmap>> bands;
    for (unsigned i = 0; i < 6; ++i)
        bands.push_back(pattern(width, 64, 10 + i, false));
    auto const fixed = pattern(width, 150, 30, true);
    auto const chrome = pattern(width, height, 40, true);
    Rect const content { 0, 50, width, 150 };
    auto const plan_at = [&](int scroll) {
        gpu::FramePlan plan;
        plan.width = width;
        plan.height = height;
        plan.background = Color::rgb(32, 48, 64);
        for (std::size_t i = 0; i < bands.size(); ++i)
            plan.layers.push_back(picture_layer(bands[i], 0, content.y + static_cast<int>(i) * 64 - scroll, content, false));
        plan.layers.push_back(picture_layer(fixed, 0, content.y, content, true));
        gpu::Layer fill;
        fill.clip = Rect { 300, 60, 12, 80 };
        fill.color = Color::rgba(255, 0, 0, 128);
        plan.layers.push_back(fill);
        plan.layers.push_back(picture_layer(chrome, 0, 0, Rect { 0, 0, width, height }, true));
        return plan;
    };

    // Copies are the picture's own bytes. A layer laid over another is
    // rounded once by each compositor, so the two may part by one for each
    // layer laid over a pixel: three here.
    held(plan_at(0), 3, "the first frame");
    {
        gpu::FramePlan opaque;
        opaque.width = width;
        opaque.height = height;
        opaque.background = Color::rgb(1, 2, 3);
        opaque.layers.push_back(picture_layer(bands[0], 13, 7, Rect { 20, 10, 200, 40 }, false));
        opaque.layers.push_back(picture_layer(bands[1], -40, 90, Rect { 0, 0, width, height }, false));
        held(opaque, 0, "copied layers");
        opaque.layers.push_back(picture_layer(fixed, 5, 20, Rect { 0, 0, width, height }, true));
        held(opaque, 1, "one layer laid over copies");
    }

    // A video's frame scaled into its place, larger and smaller, through a
    // clip: both compositors take each pixel from the four around its
    // center, the software one with weights in 256ths and the GPU with its
    // own steps between pixels, which parts them by a few levels where the
    // picture is noise from pixel to pixel, as this one is.
    {
        auto const video = pattern(96, 54, 77, false);
        gpu::FramePlan scaled;
        scaled.width = width;
        scaled.height = height;
        scaled.background = Color::rgb(9, 9, 9);
        gpu::Layer larger;
        larger.picture = video;
        larger.dest = Rect { 10, 20, 240, 135 };
        larger.clip = Rect { 30, 30, 200, 100 };
        scaled.layers.push_back(larger);
        gpu::Layer smaller = larger;
        smaller.dest = Rect { 250, 120, 64, 36 };
        smaller.clip = Rect { 0, 0, width, height };
        scaled.layers.push_back(smaller);
        scaled.layers.push_back(picture_layer(fixed, 0, 0, Rect { 0, 0, width, height }, true));
        held(scaled, 6, "scaled layers");
    }

    // A video's frame as it was decoded: luma and the color differences
    // sent as they are and made into colors by the shader, where the
    // software compositor converts the frame first. The picture is smooth,
    // so that reading the color differences between their places (the
    // GPU) and at their places (the processor) part by a level or two; a
    // wrong row of the matrix, the two differences taken for each other or
    // a plane read at the wrong pitch parts them by tens.
    {
        auto frame_of = [](int frame_width, int frame_height, bool studio_range) {
            auto yuv = std::make_shared<gpu::YuvPicture>();
            yuv->width = frame_width;
            yuv->height = frame_height;
            yuv->chroma_width = (frame_width + 1) / 2;
            yuv->chroma_height = (frame_height + 1) / 2;
            yuv->luma.resize(static_cast<std::size_t>(frame_width) * static_cast<std::size_t>(frame_height));
            yuv->chroma.resize(static_cast<std::size_t>(yuv->chroma_width) * static_cast<std::size_t>(yuv->chroma_height) * 2u);
            for (int y = 0; y < frame_height; ++y)
                for (int x = 0; x < frame_width; ++x)
                    yuv->luma[static_cast<std::size_t>(y) * static_cast<std::size_t>(frame_width) + static_cast<std::size_t>(x)]
                        = static_cast<std::uint8_t>(40 + (x * 160) / frame_width + (y * 20) / frame_height);
            for (int y = 0; y < yuv->chroma_height; ++y)
                for (int x = 0; x < yuv->chroma_width; ++x) {
                    std::size_t const at = (static_cast<std::size_t>(y) * static_cast<std::size_t>(yuv->chroma_width) + static_cast<std::size_t>(x)) * 2u;
                    yuv->chroma[at] = static_cast<std::uint8_t>(90 + (x * 70) / yuv->chroma_width);
                    yuv->chroma[at + 1] = static_cast<std::uint8_t>(170 - (y * 50) / yuv->chroma_height);
                }
            // BT.709: the studio range's numbers, or the full range's.
            float const luma = studio_range ? 255.0f / 219.0f : 1.0f;
            float const chroma = studio_range ? 255.0f / 224.0f : 1.0f;
            float const from = studio_range ? -luma * 16.0f / 255.0f : 0.0f;
            float const half = 128.0f / 255.0f;
            float const cr_r = 1.5748f * chroma, cb_g = 0.1873f * chroma, cr_g = 0.4681f * chroma, cb_b = 1.8556f * chroma;
            float const rows[3][4] = {
                { luma, 0, cr_r, from - cr_r * half },
                { luma, -cb_g, -cr_g, from + (cb_g + cr_g) * half },
                { luma, cb_b, 0, from - cb_b * half },
            };
            std::memcpy(yuv->to_rgb, rows, sizeof rows);
            return yuv;
        };
        gpu::FramePlan decoded;
        decoded.width = width;
        decoded.height = height;
        decoded.background = Color::rgb(9, 9, 9);
        gpu::Layer larger;
        larger.yuv = frame_of(128, 72, true);
        larger.dest = Rect { 10, 20, 256, 144 };
        larger.clip = Rect { 30, 30, 220, 120 };
        decoded.layers.push_back(std::move(larger));
        gpu::Layer same_size;
        same_size.yuv = frame_of(97, 55, false); // odd both ways: the last color difference covers one pixel
        same_size.dest = Rect { 215, 140, 97, 55 };
        same_size.clip = Rect { 0, 0, width, height };
        decoded.layers.push_back(std::move(same_size));
        decoded.layers.push_back(picture_layer(fixed, 0, 0, Rect { 0, 0, width, height }, true));
        std::uint64_t const sent_before = compositor->counts().uploaded_bytes;
        held(decoded, 4, "decoded video frames");
        // Each frame went as its planes: a byte and a half for a pixel.
        CHECK_EQ(compositor->counts().uploaded_bytes - sent_before, std::uint64_t { 128 * 72 + 64 * 36 * 2 + 97 * 55 + 49 * 28 * 2 });
        // The next frames of the same videos take the textures over.
        std::size_t const textures = compositor->counts().textures;
        decoded.layers[0].yuv = frame_of(128, 72, true);
        decoded.layers[1].yuv = frame_of(97, 55, false);
        held(decoded, 4, "the videos' next frames");
        CHECK_EQ(compositor->counts().textures, textures);
    }

    // Pictures drawn as planes, the way a box an animation moves is shown:
    // turned, scaled, sheared, seen in perspective, faded, and with holes
    // of its own. Both compositors read between the picture's pixels, with
    // their own steps, so noise parts them by a few levels; a plane a pixel
    // off, the wrong way up or not faded parts them by tens.
    {
        auto const card = pattern(120, 80, 91, false);
        auto const holed = pattern(90, 60, 92, true);
        gpu::FramePlan planes;
        planes.width = width;
        planes.height = height;
        planes.background = Color::rgb(40, 44, 52);
        planes.layers.push_back(picture_layer(bands[0], 0, 20, Rect { 0, 0, width, height }, false));
        auto const plane = [&](std::shared_ptr<Bitmap const> picture, std::array<double, 9> const& transform, float opacity, Rect clip) {
            gpu::Layer layer;
            layer.picture = std::move(picture);
            layer.transform = transform;
            layer.opacity = opacity;
            layer.clip = clip;
            planes.layers.push_back(std::move(layer));
        };
        Rect const all { 0, 0, width, height };
        // Turned 20 degrees about its middle, which stands at (90, 70).
        double const c = std::cos(20.0 * 3.14159265358979 / 180.0);
        double const s = std::sin(20.0 * 3.14159265358979 / 180.0);
        plane(card, { c, -s, 90 - 60 * c + 40 * s, s, c, 70 - 60 * s - 40 * c, 0, 0, 1 }, 1, all);
        // Half its size, sheared, at two thirds, through a clip.
        plane(holed, { 0.5, 0.2, 200, 0, 0.5, 30, 0, 0, 1 }, 0.66f, Rect { 190, 20, 60, 40 });
        // Seen in perspective: its right side further away.
        plane(card, { 1, 0, 170, 0.1, 1, 100, 0.002, 0, 1 }, 0.9f, all);
        // Twice its size and half off the frame.
        plane(holed, { 2, 0, -60, 0, 2, 120, 0, 0, 1 }, 1, all);
        held(planes, 4, "planes");
        // With solid edges: one much enlarged and turned, through a clip that
        // reaches past its edges but not past what is drawn beyond them, and
        // one enlarged along the frame's axes and cut at its own edges.
        planes.layers.resize(1);
        plane(pattern(12, 9, 93, true), { 10 * c, -10 * s, 150, 10 * s, 10 * c, 40, 0, 0, 1 }, 1, Rect { 136, 58, 110, 90 });
        plane(holed, { 2, 0, -60, 0, 2, 120, 0, 0, 1 }, 1, Rect { 0, 120, 120, 80 });
        planes.layers[1].solid_edges = true;
        planes.layers[2].solid_edges = true;
        held(planes, 4, "planes with solid edges");
    }

    // A scroll: the same pictures at other places. Once every band has
    // been seen, nothing is sent.
    for (int scroll : { 100, 233 })
        held(plan_at(scroll), 3, "a frame scrolled to bands not seen before");
    std::uint64_t const sent_before = compositor->counts().uploads;
    std::uint64_t const bytes_before = compositor->counts().uploaded_bytes;
    for (int scroll : { 17, 64, 130, 233, 200, 3 })
        held(plan_at(scroll), 3, "a scrolled frame");
    CHECK_EQ(compositor->counts().uploads, sent_before);
    CHECK_EQ(compositor->counts().uploaded_bytes, bytes_before);

    // A picture painted on again in place says which part changed: that
    // part alone is sent, and the frame shows it.
    {
        std::span<std::uint8_t> const pixels = chrome->writable_pixels();
        Rect const changed { 40, 10, 100, 20 };
        for (int y = changed.y; y < changed.bottom(); ++y) {
            for (int x = changed.x; x < changed.right(); ++x) {
                std::size_t const at = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)) * 4u;
                pixels[at + 0] = 250;
                pixels[at + 1] = static_cast<std::uint8_t>(x);
                pixels[at + 2] = static_cast<std::uint8_t>(y);
                pixels[at + 3] = 255;
            }
        }
        gpu::FramePlan plan = plan_at(3);
        plan.layers.back().version = 1;
        plan.layers.back().changed = changed;
        held(plan, 3, "a picture changed in part");
        CHECK_EQ(compositor->counts().uploads, sent_before + 1);
        CHECK_EQ(compositor->counts().uploaded_bytes, bytes_before + 100u * 20u * 4u);
        // The same version again sends nothing; another with no part named
        // sends the picture whole.
        held(plan, 3, "the same version again");
        CHECK_EQ(compositor->counts().uploads, sent_before + 1);
        plan.layers.back().version = 2;
        plan.layers.back().changed = Rect {};
        held(plan, 3, "a picture changed whole");
        CHECK_EQ(compositor->counts().uploaded_bytes,
            bytes_before + 100u * 20u * 4u + static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 4u);
    }

    // A picture that is gone and not drawn takes its texture with it; one
    // that lives keeps it, drawn or not.
    {
        std::size_t const textures = compositor->counts().textures;
        gpu::FramePlan plan = plan_at(0);
        plan.layers.erase(plan.layers.begin()); // band 0 not drawn, still alive
        held(plan, 3, "a frame without the first band");
        CHECK_EQ(compositor->counts().textures, textures);
        bands[0].reset();
        held(plan, 3, "the same after the band died");
        CHECK_EQ(compositor->counts().textures, textures - 1);
        bands[0] = pattern(width, 64, 99, false);
    }

    // A target whose memory is a dmabuf, where the device exports them:
    // drawn into and read back like the other.
    if (compositor->device().exports()) {
        std::vector<std::uint64_t> const modifiers = compositor->exportable_modifiers();
        std::cout << "  exports dmabufs in " << modifiers.size() << " layouts\n";
        CHECK(!modifiers.empty());
        gpu::vulkan::Compositor::Exported exported;
        gpu::vulkan::Compositor::Target* const shown = compositor->make_exported_target(width, height, modifiers, exported);
        CHECK(shown != nullptr);
        if (shown) {
            CHECK(exported.descriptor >= 0);
            CHECK(!exported.planes.empty());
            CHECK(exported.planes.empty() || exported.planes[0].stride >= static_cast<std::uint32_t>(width) * 4u);
            gpu::FramePlan const plan = plan_at(40);
            Bitmap software(1, 1);
            gpu::compose(plan, software);
            Bitmap from_gpu(1, 1);
            // Twice: the second frame takes the target back from who shows it.
            bool const drawn = compositor->render(plan, *shown) && compositor->render(plan, *shown) && compositor->read_back(*shown, from_gpu);
            CHECK(drawn);
            if (drawn)
                CHECK(greatest_difference(software, from_gpu) <= 3);
            else
                std::cerr << compositor->error() << "\n";
            if (exported.descriptor >= 0)
                close(exported.descriptor);
            compositor->destroy_target(shown);
        } else {
            std::cerr << compositor->error() << "\n";
        }
    } else {
        std::cout << "  this device exports no dmabufs: that target is not run\n";
    }
    compositor->destroy_target(target);
}

// A video decoded by the GPU the compositor draws with never comes to the
// processor: the decoder leaves each picture's planes on the GPU and the
// compositor takes them over. Held to the same stream decoded by the same
// hardware and read back, drawn by the same compositor: the two frames may
// differ by a rounding, no more. Run where the machine has a GPU that both
// decodes VP9 through Vulkan and draws; said and passed over elsewhere.
// A page's process has a device of its own: what it draws is taken over by
// the window's compositor, on a second device of the same GPU.
void test_pictures_drawn_on_another_device()
{
    std::string error;
    gpu::vulkan::DeviceWish wish;
    wish.exports = true;
    wish.software_too = true;
    std::unique_ptr<gpu::vulkan::Device> device = gpu::vulkan::Device::open(wish, error);
    std::shared_ptr<gpu::vulkan::Device const> const apart = device ? gpu::vulkan::Device::open(wish, error) : nullptr;
    if (!device || !apart || !device->identity() || !(device->identity() == apart->identity())) {
        std::cout << "no GPU that hands pictures over (" << error << "): pictures drawn on another device are not run\n";
        return;
    }
    std::cout << "pictures drawn on another device of " << device->name() << "\n";
    std::shared_ptr<gpu::raster::PagePainter> const painter = gpu::raster::make_page_painter_apart(apart, error);
    CHECK(painter != nullptr);
    std::unique_ptr<gpu::vulkan::Compositor> const compositor = gpu::vulkan::Compositor::create(std::move(device), error);
    CHECK(compositor != nullptr);
    if (!painter || !compositor)
        return;
    int const width = 200;
    int const height = 120;
    gpu::vulkan::Compositor::Target* const target = compositor->make_target(width, height);
    CHECK(target != nullptr);
    if (!target)
        return;

    paint::DisplayList list;
    list.width = width;
    list.height = height;
    list.clips.push_back({ Rect { 0, 0, width, height }, 0 });
    auto const fill = [&](Rect rect, Color color) {
        paint::DisplayList::Item item;
        item.kind = paint::DisplayList::Kind::FillRect;
        item.bounds = rect;
        item.color = color;
        list.items.push_back(item);
    };
    fill({ 0, 0, width, height }, Color::rgb(250, 240, 230));
    fill({ 10, 10, 90, 50 }, Color::rgb(20, 120, 200));
    fill({ 60, 40, 100, 70 }, Color::rgb(200, 30, 60));
    auto const recording = std::make_shared<gpu::raster::Recording const>(list, Color::rgb(0, 0, 0));
    Rect const part { 20, 0, 150, 100 };
    auto const shown = [&](std::shared_ptr<gpu::raster::OnGpu const> there, Bitmap& into) {
        gpu::FramePlan plan;
        plan.width = width;
        plan.height = height;
        plan.background = Color::rgb(1, 2, 3);
        gpu::Layer layer;
        layer.drawn = std::make_shared<gpu::raster::DrawnPicture const>(recording, part, std::move(there));
        layer.x = 5;
        layer.y = 6;
        layer.clip = { 0, 0, width, height };
        plan.layers.push_back(layer);
        return compositor->render(plan, *target) && compositor->read_back(*target, into);
    };
    Bitmap expected(width, height, Color::rgb(1, 2, 3));
    {
        Bitmap cut(part.width, part.height);
        cut.blit(*recording->software(), -part.x, -part.y);
        expected.blit(cut, 5, 6);
    }

    std::shared_ptr<gpu::raster::OnGpu const> there = painter->draw(list, part);
    CHECK(there && there->shared && there->shared->plane.descriptor >= 0);
    if (!there || !there->shared)
        return;
    Bitmap drawn(1, 1);
    CHECK(shown(there, drawn));
    CHECK_EQ(greatest_difference(drawn, expected), 0);
    CHECK_EQ(compositor->counts().drawn_there, 1u);
    CHECK_EQ(compositor->counts().uploads, 0u);
    // Again from where it is, and its painter can still read it.
    CHECK(shown(there, drawn));
    CHECK_EQ(greatest_difference(drawn, expected), 0);
    Bitmap read(1, 1);
    CHECK(painter->read_back(*there, read));
    CHECK(read.width() == part.width && read.pixel(0, 20) == recording->software()->pixel(part.x, part.y + 20));
    CHECK(shown(there, drawn));
    CHECK_EQ(greatest_difference(drawn, expected), 0);
    CHECK_EQ(compositor->counts().uploads, 0u);

    // The same, said in a message's bytes with a descriptor beside them, by a
    // page that is gone by the time the window shows it.
    {
        std::shared_ptr<ui::ScrollPicture> scroll = std::make_shared<ui::ScrollPicture>();
        ui::BandPicture band;
        band.drawn = std::make_shared<gpu::raster::DrawnPicture const>(recording, part, painter->draw(list, part));
        scroll->bands.emplace_back(0, band);
        band.drawn = nullptr;
        std::optional<ui::PageDrawn> window;
        {
            ui::PictureSender sender;
            ui::PictureReader reader(sender.let_go());
            ui::SaidDrawn const said = sender.say({ nullptr, std::move(scroll), nullptr });
            CHECK_EQ(said.along.size(), 0u); // its number says it all
            window = reader.read(said);
        }
        CHECK(window && window->scroll && window->scroll->bands.size() == 1 && window->scroll->bands.front().second.drawn);
        if (!window || !window->scroll || window->scroll->bands.empty() || !window->scroll->bands.front().second.drawn)
            return;
        std::shared_ptr<gpu::raster::DrawnPicture const> const came = window->scroll->bands.front().second.drawn;
        CHECK(came->on_gpu() && came->on_gpu()->device == nullptr);
        std::uint64_t const before = compositor->counts().drawn_there;
        CHECK(shown(came->on_gpu(), drawn));
        CHECK_EQ(greatest_difference(drawn, expected), 0);
        CHECK_EQ(compositor->counts().drawn_there, before + 1);
        // Its pixels, for who needs them on the processor.
        gpu::raster::set_pixel_fetcher(gpu::vulkan::make_pixel_fetcher(compositor->shared_device()));
        std::shared_ptr<Bitmap const> const pixels = came->software();
        gpu::raster::set_pixel_fetcher(nullptr);
        CHECK(pixels && pixels->width() == part.width && pixels->height() == part.height);
        Bitmap cut(part.width, part.height);
        cut.blit(*recording->software(), -part.x, -part.y);
        CHECK(pixels && pixels->pixels() == cut.pixels());
        // Drawn again after it was read.
        CHECK(shown(came->on_gpu(), drawn));
        CHECK_EQ(greatest_difference(drawn, expected), 0);
    }

    // The window holds what is painted in, and no more than that.
    CHECK_EQ(gpu::made_pictures()->counts().pictures, 1u);
    CHECK(gpu::made_pictures()->counts().bytes >= static_cast<std::uint64_t>(part.width) * static_cast<std::uint64_t>(part.height) * 4u);

    // What is said wrongly of a picture is not taken over: another GPU's,
    // another size, memory too small for it. It comes by the processor.
    auto const said_wrongly = [&](auto const& change) {
        auto shared = std::make_shared<gpu::SharedImage>();
        shared->device = there->shared->device;
        shared->plane = there->shared->plane;
        shared->plane.descriptor = -1;
        change(*shared);
        auto wrong = std::make_shared<gpu::raster::OnGpu>();
        wrong->shared = std::move(shared);
        std::uint64_t const before = compositor->counts().drawn_there;
        Bitmap into(1, 1);
        CHECK(shown(wrong, into));
        CHECK_EQ(greatest_difference(into, expected), 0);
        CHECK_EQ(compositor->counts().drawn_there, before);
    };
    said_wrongly([](gpu::SharedImage& image) { image.device.device[3] ^= 1; });
    said_wrongly([](gpu::SharedImage& image) { image.plane.width += 1; });
    said_wrongly([&](gpu::SharedImage& image) {
        image.plane.descriptor = ::dup(there->shared->plane.descriptor);
        image.plane.allocation_size = 4096;
    });
}

void test_shared_video_frames()
{
    std::string error;
    gpu::vulkan::DeviceWish wish;
    wish.exports = true;
    std::unique_ptr<gpu::vulkan::Device> device = gpu::vulkan::Device::open(wish, error);
    if (!device || device->is_software() || !device->identity()) {
        std::cout << "no GPU that takes shared pictures (" << (device ? "it cannot say which GPU it is" : error) << "): shared video frames are not run\n";
        return;
    }
    std::unique_ptr<gpu::vulkan::Compositor> compositor = gpu::vulkan::Compositor::create(std::move(device), error);
    CHECK(compositor != nullptr);
    if (!compositor)
        return;
    std::unique_ptr<media::FrameDecoder> shares = media::open_frame_decoder("V_VP9", {}, error);
    std::unique_ptr<media::FrameDecoder> reads = media::open_frame_decoder("V_VP9", {}, error);
    if (!shares || !reads || shares->device().find("Vulkan Video") == std::string::npos) {
        std::cout << "no VP9 decoder on Vulkan Video (" << (shares ? shares->device() : error) << "): shared video frames are not run\n";
        return;
    }
    CHECK(compositor->take_shared_pictures());
    shares->share_pictures(true);

    auto const fixture = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "vp9-144p.webm";
    std::ifstream in(fixture, std::ios::binary);
    std::vector<std::uint8_t> const stream { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    media::WebmParser parser;
    CHECK(parser.append(stream));
    std::vector<media::WebmFrame> const blocks = parser.take_frames();
    CHECK(!blocks.empty());

    int const width = 320;
    int const height = 200;
    gpu::vulkan::Compositor::Target* const target = compositor->make_target(width, height);
    CHECK(target != nullptr);
    if (!target)
        return;
    auto const drawn = [&](std::shared_ptr<gpu::YuvPicture const> const& frame, Bitmap& into) {
        gpu::FramePlan plan;
        plan.width = width;
        plan.height = height;
        plan.background = Color::rgb(9, 9, 9);
        gpu::Layer layer;
        layer.yuv = frame;
        layer.dest = Rect { 8, 4, 300, 180 };
        layer.clip = Rect { 0, 0, width, height };
        plan.layers.push_back(std::move(layer));
        return compositor->render(plan, *target) && compositor->read_back(*target, into);
    };

    std::size_t compared = 0;
    std::size_t left_on_gpu = 0;
    int apart = 0;
    bool planes_same = true;
    // Each frame is said in a message first, as a page says it.
    ui::PictureSender sender;
    ui::PictureReader reader(sender.let_go());
    gpu::raster::set_pixel_fetcher(gpu::vulkan::make_pixel_fetcher(compositor->shared_device()));
    auto const said_and_read = [&](std::shared_ptr<gpu::YuvPicture const> frame) -> std::shared_ptr<gpu::YuvPicture const> {
        auto patches = std::make_shared<ui::PicturePatches>();
        ui::PicturePatch patch;
        patch.decoded = std::move(frame);
        patches->push_back(std::move(patch));
        std::optional<ui::PageDrawn> const window = reader.read(sender.say({ nullptr, nullptr, std::move(patches) }));
        return window && window->patches ? window->patches->front().decoded : nullptr;
    };
    std::shared_ptr<gpu::YuvPicture const> kept;
    Bitmap kept_frame(1, 1);
    std::uint64_t const sent_before = compositor->counts().uploaded_bytes;
    std::uint64_t sent_for_read_back = 0;
    for (media::WebmFrame const& block : blocks) {
        media::FrameDecoder::Result shared = shares->decode(block.data, true);
        media::FrameDecoder::Result read = reads->decode(block.data, true);
        CHECK(shared.ok && read.ok);
        if (!shared.shown || !read.shown)
            continue;
        std::shared_ptr<gpu::YuvPicture const> const a = said_and_read(media::decoded_picture(std::move(*shared.shown), shared.colour));
        std::shared_ptr<gpu::YuvPicture const> const b = media::decoded_picture(std::move(*read.shown), read.colour);
        CHECK(a && b);
        if (!a || !b)
            continue;
        left_on_gpu += a->on_gpu != nullptr;
        CHECK(b->on_gpu == nullptr);
        Bitmap from_shared(1, 1);
        Bitmap from_read(1, 1);
        std::uint64_t const before = compositor->counts().uploaded_bytes;
        bool const first = drawn(a, from_shared);
        std::uint64_t const between = compositor->counts().uploaded_bytes;
        bool const second = drawn(b, from_read);
        sent_for_read_back += compositor->counts().uploaded_bytes - between;
        CHECK(first && second);
        if (!first || !second) {
            std::cerr << compositor->error() << "\n";
            break;
        }
        // Nothing was sent for the frame left on the GPU.
        CHECK_EQ(between - before, std::uint64_t { 0 });
        apart = std::max(apart, greatest_difference(from_shared, from_read));
        ++compared;
        // Every fourth frame's planes are fetched to the processor after
        // all: the bytes the other decoder read back.
        if (compared % 4 == 0)
            planes_same = planes_same && a->have_planes() && a->luma == b->luma && a->chroma == b->chroma;
        if (compared == 3) {
            kept = a;
            kept_frame = from_shared;
        }
    }
    gpu::raster::set_pixel_fetcher(nullptr);
    std::cout << "shared video frames on " << compositor->device().name() << ": " << compared << " frames, " << left_on_gpu
              << " left on the GPU, at most " << apart << " from the same frames read back; " << sent_for_read_back
              << " bytes sent for those, " << (compositor->counts().uploaded_bytes - sent_before - sent_for_read_back) << " for the shared\n";
    CHECK(compared >= 20);
    CHECK_EQ(left_on_gpu, compared);
    CHECK(apart <= 1);
    CHECK(planes_same);
    CHECK_EQ(compositor->counts().shared_frames, static_cast<std::uint64_t>(compared));
    // A frame still held when its decoder is gone is drawn as it was: the
    // compositor's own hold on the planes keeps them.
    shares.reset();
    if (kept) {
        Bitmap again(1, 1);
        CHECK(drawn(kept, again));
        CHECK_EQ(greatest_difference(again, kept_frame), 0);
    }
    compositor->destroy_target(target);
}

#endif

}

int main()
{
    test_software_compose();
    test_software_planes();
    test_shaders();
#ifdef SASHFOLD_VULKAN
    test_gpu();
    test_shared_video_frames();
    test_pictures_drawn_on_another_device();
#endif
    return test::report("gpu_compositor");
}
