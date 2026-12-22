#pragma once

// The rasterizer's way to the GPU, through Metal: the pictures on the
// device, the commands, and the one rectangle everything is drawn as. It is
// a part of Rasterizer.cpp, which includes it where its own helpers are
// already in sight, and is of no use to anything else; gpu/raster/
// RasterizerVulkan.h is the same for Vulkan, and what it says of each call
// holds here.
//
// Metal is spoken through the Objective-C runtime (platform/macos/Objc.h).
// A picture is written as soon as it is sent, where Vulkan writes it at the
// next flush before anything drawn in it; both ways it is there before a
// rectangle that reads it is drawn.

#include "gpu/metal/Compositor.h"
#include "gpu/raster/Rasterizer.h"
#include "gpu/raster/Shaders.h"
#include "platform/macos/Objc.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace sashfold::gpu::raster {

// A picture on the device: read by a shader, and, when it was made to be,
// drawn into. Red first, as a Bitmap has it, the colors premultiplied.
struct Texture {
    id image = nullptr;
    int width = 0;
    int height = 0;
    bool drawn = false;
    std::uint64_t used = 0; // the play it was last drawn in
    std::uint64_t bytes() const { return static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 4u; }
};

// gpu/raster/Shaders.h's two, in Metal's language, with the compositor's
// vertex stage (which turns the frame over: Metal's clip space counts up).
inline char const* const metal_shader_source = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct Constants { float4 dest; float4 source; float4 color; float4 clip; };
struct Varying { float4 position [[position]]; float2 coordinate; };

vertex Varying quad_vertex(uint index [[vertex_id]], constant Constants& c [[buffer(0)]])
{
    float2 corner = float2(float(index & 1u), float((index >> 1u) & 1u));
    float2 placed = mix(c.dest.xy, c.dest.zw, corner);
    Varying out;
    out.position = float4(placed.x, -placed.y, 0.0, 1.0);
    out.coordinate = mix(c.source.xy, c.source.zw, corner);
    return out;
}

static float coverage(Varying in, constant Constants& c, texture2d<float> clip, sampler s)
{
    return clip.sample(s, (in.position.xy - c.clip.xy) * c.clip.zw).r;
}

fragment float4 picture_fragment(Varying in [[stage_in]], constant Constants& c [[buffer(0)]],
    texture2d<float> picture [[texture(0)]], texture2d<float> clip [[texture(1)]], sampler s [[sampler(0)]])
{
    return picture.sample(s, in.coordinate) * c.color * coverage(in, c, clip, s);
}

fragment float4 fill_fragment(Varying in [[stage_in]], constant Constants& c [[buffer(0)]],
    texture2d<float> clip [[texture(1)]], sampler s [[sampler(0)]])
{
    return c.color * coverage(in, c, clip, s);
}
)MSL";

struct Backend {
    // What draws a rectangle (an MTLRenderPipelineState), and what a clip's
    // coverage is read from (an MTLTexture).
    using Pipeline = id;
    using ClipSet = id;

    metal::Device const& gpu;
    // The rasterizer's own: why it failed, whether the device is gone, and
    // what it has done.
    std::string& error;
    bool& lost;
    Rasterizer::Counts& counts;

    id library = nullptr;
    id sampler = nullptr;
    Pipeline picture_over = nullptr;
    Pipeline picture_copy = nullptr;
    Pipeline fill_over = nullptr;
    Pipeline fill_erase = nullptr;
    Texture white;
    id commands = nullptr; // the commands being recorded, ours while they are
    id encoder = nullptr; // the pass that is open
    std::vector<std::uint8_t> fetched;
    std::uint64_t texture_bytes = 0;
    // What the pass that is open was last told, so it is not told again.
    id bound = nullptr;
    id bound_textures[2] = { nullptr, nullptr };
    Rect bound_scissor;
    bool scissored = false;
    int pass_width = 0;
    int pass_height = 0;
    bool recording = false;

    struct Region {
        unsigned long x, y, z;
        unsigned long width, height, depth;
    };

    Backend(metal::Device const& the_device, std::string& the_error, bool& is_lost, Rasterizer::Counts& the_counts)
        : gpu(the_device)
        , error(the_error)
        , lost(is_lost)
        , counts(the_counts)
    {
    }

    bool fail(char const* what)
    {
        error = what;
        return false;
    }

    bool fail(std::string what)
    {
        error = std::move(what);
        return false;
    }

    static void let_go(id& object)
    {
        if (object)
            platform::objc::Msg<void()>::call(object, "release");
        object = nullptr;
    }

    std::uint32_t largest_picture() const { return gpu.largest_picture(); }
    static ClipSet clip_set(Texture const& texture) { return texture.image; }
    static bool drawn(Texture const& texture) { return texture.drawn; }
    static void forget(Texture& texture) { texture.drawn = false; }
    void readable(Texture&) { }
    void settle() { } // every flush waits for the GPU

    // --- What is made once ------------------------------------------------------

    // Colors are premultiplied: what is drawn is added to what of the
    // picture its alpha leaves; an opening (`source_factor` zero) adds
    // nothing.
    Pipeline make_pipeline(char const* fragment, bool blend, unsigned long source_factor)
    {
        using namespace platform::objc;
        id const vertex_function = Msg<id(id)>::call(library, "newFunctionWithName:", string("quad_vertex"));
        id const fragment_function = Msg<id(id)>::call(library, "newFunctionWithName:", string(fragment));
        id pipeline = nullptr;
        if (vertex_function && fragment_function) {
            id const descriptor = Msg<id()>::call(Msg<id()>::call(cls("MTLRenderPipelineDescriptor"), "alloc"), "init");
            Msg<void(id)>::call(descriptor, "setVertexFunction:", vertex_function);
            Msg<void(id)>::call(descriptor, "setFragmentFunction:", fragment_function);
            id const attachment = Msg<id(unsigned long)>::call(Msg<id()>::call(descriptor, "colorAttachments"), "objectAtIndexedSubscript:", 0);
            Msg<void(unsigned long)>::call(attachment, "setPixelFormat:", 70); // red, green, blue, alpha: eight bits each
            if (blend) {
                Msg<void(BOOL)>::call(attachment, "setBlendingEnabled:", YES);
                Msg<void(unsigned long)>::call(attachment, "setSourceRGBBlendFactor:", source_factor);
                Msg<void(unsigned long)>::call(attachment, "setDestinationRGBBlendFactor:", 5); // one minus the source's alpha
                Msg<void(unsigned long)>::call(attachment, "setSourceAlphaBlendFactor:", source_factor);
                Msg<void(unsigned long)>::call(attachment, "setDestinationAlphaBlendFactor:", 5);
            }
            id problem = nullptr;
            pipeline = Msg<id(id, id*)>::call(gpu.device(), "newRenderPipelineStateWithDescriptor:error:", descriptor, &problem);
            Msg<void()>::call(descriptor, "release");
        }
        if (vertex_function)
            Msg<void()>::call(vertex_function, "release");
        if (fragment_function)
            Msg<void()>::call(fragment_function, "release");
        return pipeline;
    }

    bool start()
    {
        using namespace platform::objc;
        Pool const pool;
        id problem = nullptr;
        library = Msg<id(id, id, id*)>::call(gpu.device(), "newLibraryWithSource:options:error:", string(metal_shader_source), nullptr, &problem);
        if (!library)
            return fail("a shader was refused: " + (problem ? utf8(Msg<id()>::call(problem, "localizedDescription")) : std::string()));
        picture_over = make_pipeline("picture_fragment", true, 1);
        picture_copy = make_pipeline("picture_fragment", false, 1);
        fill_over = make_pipeline("fill_fragment", true, 1);
        fill_erase = make_pipeline("fill_fragment", true, 0);
        if (!picture_over || !picture_copy || !fill_over || !fill_erase)
            return fail("a pipeline was refused");
        // Everything is drawn a pixel of its picture to a pixel of the
        // target: the nearest one is the one, which is what a new
        // descriptor says.
        id const descriptor = Msg<id()>::call(Msg<id()>::call(cls("MTLSamplerDescriptor"), "alloc"), "init");
        sampler = Msg<id(id)>::call(gpu.device(), "newSamplerStateWithDescriptor:", descriptor);
        Msg<void()>::call(descriptor, "release");
        if (!sampler)
            return fail("no sampler");
        // No clip at all is a picture of one white pixel.
        if (!make_texture(white, 1, 1, false))
            return false;
        std::uint8_t const one[4] = { 255, 255, 255, 255 };
        return send(white, Rect { 0, 0, 1, 1 }, one);
    }

    void release(Texture& texture)
    {
        if (texture.image)
            texture_bytes -= std::min(texture_bytes, texture.bytes());
        let_go(texture.image);
        texture = Texture {};
    }

    // Everything the rasterizer keeps has been released by now (its State).
    ~Backend()
    {
        release(white);
        let_go(encoder);
        let_go(commands);
        let_go(picture_over);
        let_go(picture_copy);
        let_go(fill_over);
        let_go(fill_erase);
        let_go(sampler);
        let_go(library);
    }

    // --- Pictures on the device ---------------------------------------------------

    bool make_texture(Texture& texture, int width, int height, bool drawn_into)
    {
        using namespace platform::objc;
        if (width <= 0 || height <= 0 || static_cast<std::uint32_t>(std::max(width, height)) > gpu.largest_picture())
            return fail("a picture of that size cannot be made");
        Pool const pool;
        id const descriptor = Msg<id(unsigned long, unsigned long, unsigned long, BOOL)>::call(cls("MTLTextureDescriptor"),
            "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", 70, static_cast<unsigned long>(width), static_cast<unsigned long>(height), NO);
        Msg<void(unsigned long)>::call(descriptor, "setUsage:", drawn_into ? 5 : 1); // read by a shader; and drawn into
        texture.image = Msg<id(id)>::call(gpu.device(), "newTextureWithDescriptor:", descriptor);
        if (!texture.image)
            return fail("no picture");
        texture.width = width;
        texture.height = height;
        texture_bytes += texture.bytes();
        return true;
    }

    // --- Commands -----------------------------------------------------------------

    bool begin()
    {
        using namespace platform::objc;
        if (recording)
            return true;
        Pool const pool;
        commands = Msg<id()>::call(gpu.queue(), "commandBuffer");
        if (!commands)
            return fail("no commands could be begun");
        Msg<id()>::call(commands, "retain");
        recording = true;
        bound = nullptr;
        return true;
    }

    // What has been recorded is done by the GPU, and waited for.
    bool flush()
    {
        using namespace platform::objc;
        if (!recording)
            return true;
        recording = false;
        Pool const pool;
        Msg<void()>::call(commands, "commit");
        Msg<void()>::call(commands, "waitUntilCompleted");
        id const problem = Msg<id()>::call(commands, "error");
        std::string const said = problem ? utf8(Msg<id()>::call(problem, "localizedDescription")) : std::string();
        let_go(commands);
        if (problem)
            return fail("the GPU did not finish: " + said);
        return true;
    }

    // `part` of a texture written from bytes already premultiplied, their
    // rows one after another.
    bool send(Texture& texture, Rect part, std::uint8_t const* bytes)
    {
        using namespace platform::objc;
        Region const region { static_cast<unsigned long>(part.x), static_cast<unsigned long>(part.y), 0,
            static_cast<unsigned long>(part.width), static_cast<unsigned long>(part.height), 1 };
        Msg<void(Region, unsigned long, void const*, unsigned long)>::call(texture.image, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:", region,
            0, bytes, static_cast<unsigned long>(part.width) * 4u);
        ++counts.uploads;
        counts.uploaded_bytes += static_cast<std::uint64_t>(part.width) * static_cast<std::uint64_t>(part.height) * 4u;
        return true;
    }

    // A whole bitmap sent to a texture of its size, premultiplied on the way.
    bool send_bitmap(Texture& texture, Bitmap const& bitmap)
    {
        std::size_t const pixels = static_cast<std::size_t>(bitmap.width()) * static_cast<std::size_t>(bitmap.height());
        std::vector<std::uint8_t> made(pixels * 4);
        premultiply(bitmap.pixels().data(), made.data(), pixels);
        return send(texture, Rect { 0, 0, bitmap.width(), bitmap.height() }, made.data());
    }

    // --- Drawing ------------------------------------------------------------------

    void close_pass()
    {
        if (!encoder)
            return;
        platform::objc::Msg<void()>::call(encoder, "endEncoding");
        let_go(encoder);
    }

    // A pass into the first `width` by `height` pixels of a picture, which
    // keeps what it holds or is cleared.
    void open_pass(Texture& target, int width, int height, bool keep)
    {
        using namespace platform::objc;
        Pool const pool;
        struct ClearColor {
            double red, green, blue, alpha;
        };
        struct Viewport {
            double x, y, width, height, near, far;
        };
        id const pass = Msg<id()>::call(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
        id const attachment = Msg<id(unsigned long)>::call(Msg<id()>::call(pass, "colorAttachments"), "objectAtIndexedSubscript:", 0);
        Msg<void(id)>::call(attachment, "setTexture:", target.image);
        Msg<void(unsigned long)>::call(attachment, "setLoadAction:", keep ? 1 : 2);
        Msg<void(unsigned long)>::call(attachment, "setStoreAction:", 1);
        Msg<void(ClearColor)>::call(attachment, "setClearColor:", ClearColor { 0, 0, 0, 0 });
        encoder = Msg<id(id)>::call(commands, "renderCommandEncoderWithDescriptor:", pass);
        if (encoder) {
            Msg<id()>::call(encoder, "retain");
            Msg<void(Viewport)>::call(encoder, "setViewport:", Viewport { 0, 0, static_cast<double>(width), static_cast<double>(height), 0, 1 });
            Msg<void(id, unsigned long)>::call(encoder, "setFragmentSamplerState:atIndex:", sampler, 0);
        }
        target.drawn = true;
        pass_width = width;
        pass_height = height;
        bound = nullptr;
        bound_textures[0] = bound_textures[1] = nullptr;
        scissored = false;
    }

    // One rectangle in the open pass: from a picture or as a color, through
    // a clip's coverage, inside a scissor.
    void draw(Pipeline pipeline, Texture const* picture, ClipSet clip, Rect const& scissor_rect, Constants const& constants)
    {
        using namespace platform::objc;
        if (!encoder)
            return;
        // Metal takes no scissor past the pass's edges, and none that is
        // empty: nothing is drawn through that one.
        int const left = std::max(scissor_rect.x, 0);
        int const top = std::max(scissor_rect.y, 0);
        int const right = std::min(scissor_rect.right(), pass_width);
        int const bottom = std::min(scissor_rect.bottom(), pass_height);
        if (right <= left || bottom <= top)
            return;
        Rect const within { left, top, right - left, bottom - top };
        if (pipeline != bound) {
            Msg<void(id)>::call(encoder, "setRenderPipelineState:", pipeline);
            bound = pipeline;
        }
        // A run of glyphs is hundreds of rectangles through one clip from
        // one page of the atlas: what does not change is not set again.
        if (!scissored || !(within == bound_scissor)) {
            struct Scissor {
                unsigned long x, y, width, height;
            };
            Msg<void(Scissor)>::call(encoder, "setScissorRect:",
                Scissor { static_cast<unsigned long>(within.x), static_cast<unsigned long>(within.y), static_cast<unsigned long>(within.width),
                    static_cast<unsigned long>(within.height) });
            bound_scissor = within;
            scissored = true;
        }
        id const textures[2] = { picture ? picture->image : white.image, clip ? clip : white.image };
        for (unsigned long i = 0; i < 2; ++i) {
            if (textures[i] != bound_textures[i]) {
                Msg<void(id, unsigned long)>::call(encoder, "setFragmentTexture:atIndex:", textures[i], i);
                bound_textures[i] = textures[i];
            }
        }
        Msg<void(void const*, unsigned long, unsigned long)>::call(encoder, "setVertexBytes:length:atIndex:", &constants, sizeof constants, 0);
        Msg<void(void const*, unsigned long, unsigned long)>::call(encoder, "setFragmentBytes:length:atIndex:", &constants, sizeof constants, 0);
        Msg<void(unsigned long, unsigned long, unsigned long)>::call(encoder, "drawPrimitives:vertexStart:vertexCount:", 4, 0, 4);
    }

    // `part` of a picture as the device holds it, its rows one after
    // another: everything recorded is done first. The bytes are good until
    // the next fetch.
    std::uint8_t const* fetch(Texture& texture, Rect part, bool)
    {
        using namespace platform::objc;
        Pool const pool;
#if defined(__x86_64__)
        // Where the GPU has memory of its own, the processor's copy of the
        // picture is brought up to date first.
        if (!begin())
            return nullptr;
        if (id const blit = Msg<id()>::call(commands, "blitCommandEncoder")) {
            Msg<void(id)>::call(blit, "synchronizeResource:", texture.image);
            Msg<void()>::call(blit, "endEncoding");
        }
#endif
        if (!flush())
            return nullptr;
        fetched.resize(static_cast<std::size_t>(part.width) * static_cast<std::size_t>(part.height) * 4u);
        Region const region { static_cast<unsigned long>(part.x), static_cast<unsigned long>(part.y), 0,
            static_cast<unsigned long>(part.width), static_cast<unsigned long>(part.height), 1 };
        Msg<void(void*, unsigned long, Region, unsigned long)>::call(texture.image, "getBytes:bytesPerRow:fromRegion:mipmapLevel:", fetched.data(),
            static_cast<unsigned long>(part.width) * 4u, region, 0);
        return fetched.data();
    }
};

}
