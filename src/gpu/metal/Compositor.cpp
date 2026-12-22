#include "gpu/metal/Compositor.h"

#include "gpu/Shaders.h"
#include "gpu/raster/DrawnPicture.h"
#include "platform/macos/Objc.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <optional>
#include <vector>

extern "C" id MTLCreateSystemDefaultDevice(void);

namespace sashfold::gpu::metal {

namespace {

using namespace platform::objc;

// Metal's constants, by their values (its headers are Objective-C).
constexpr unsigned long format_r8_unorm = 10;
constexpr unsigned long format_rg8_unorm = 30;
constexpr unsigned long format_rgba8_unorm = 70;
constexpr unsigned long format_bgra8_unorm = 80;
constexpr unsigned long usage_shader_read = 1;
constexpr unsigned long usage_render_target = 4;
constexpr unsigned long blend_one = 1;
constexpr unsigned long blend_source_alpha = 4;
constexpr unsigned long blend_one_minus_source_alpha = 5;
constexpr unsigned long load_clear = 2;
constexpr unsigned long store_store = 1;
constexpr unsigned long primitive_triangle_strip = 4;
constexpr unsigned long filter_linear = 1;

struct Region {
    unsigned long x, y, z;
    unsigned long width, height, depth;
};
struct ClearColor {
    double red, green, blue, alpha;
};
struct Viewport {
    double x, y, width, height, near, far;
};
struct Scissor {
    unsigned long x, y, width, height;
};

// The shaders, in Metal's language. They are gpu/Shaders.h's, said again:
// a layer is one rectangle, its four corners made from the vertex's number
// and placed by the constants. Metal's clip space counts up where the
// plan's pixels count down, so each vertex stage turns the frame over.
char const* const shader_source = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct Quad { float4 dest; float4 source; float4 color; };
struct Yuv { float4 dest; float4 source; float4 color; float4 row0; float4 row1; float4 row2; float4 within; };
struct Plane { float4 row0; float4 row1; float4 row2; float4 source; float4 scale; float4 show; };
struct Varying { float4 position [[position]]; float2 coordinate; };

static float2 corner_of(uint index) { return float2(float(index & 1u), float((index >> 1u) & 1u)); }

vertex Varying quad_vertex(uint index [[vertex_id]], constant Quad& c [[buffer(0)]])
{
    float2 corner = corner_of(index);
    float2 placed = mix(c.dest.xy, c.dest.zw, corner);
    Varying out;
    out.position = float4(placed.x, -placed.y, 0.0, 1.0);
    out.coordinate = mix(c.source.xy, c.source.zw, corner);
    return out;
}

fragment float4 picture_fragment(Varying in [[stage_in]], constant Quad& c [[buffer(0)]],
    texture2d<float> picture [[texture(0)]], sampler s [[sampler(0)]])
{
    return picture.sample(s, in.coordinate) * c.color;
}

fragment float4 fill_fragment(Varying in [[stage_in]], constant Quad& c [[buffer(0)]])
{
    return c.color;
}

fragment float4 yuv_fragment(Varying in [[stage_in]], constant Yuv& c [[buffer(0)]],
    texture2d<float> luma [[texture(0)]], texture2d<float> chroma [[texture(1)]], sampler s [[sampler(0)]])
{
    float2 least = c.within.xy;
    float2 most = c.within.zw;
    float2 inset = c.color.yz;
    float2 at = clamp(in.coordinate, least, most);
    float2 chroma_at = clamp(at + float2(c.color.x, 0.0), least + inset, most - inset);
    float y = luma.sample(s, at).r;
    float2 differences = chroma.sample(s, chroma_at).rg;
    float4 sampled = float4(y, differences.x, differences.y, 1.0);
    return float4(dot(c.row0, sampled), dot(c.row1, sampled), dot(c.row2, sampled), 1.0);
}

vertex Varying plane_vertex(uint index [[vertex_id]], constant Plane& c [[buffer(0)]])
{
    float2 at = mix(c.source.xy, c.source.zw, corner_of(index));
    float3 point = float3(at, 1.0);
    float x = dot(c.row0.xyz, point);
    float y = dot(c.row1.xyz, point);
    float w = dot(c.row2.xyz, point);
    Varying out;
    out.position = float4(x * c.scale.x - w, -(y * c.scale.y - w), 0.0, w);
    out.coordinate = at;
    return out;
}

static float4 plane_tap(texture2d<float> picture, float2 at)
{
    if (at.x < 0.0 || at.y < 0.0 || at.x >= float(picture.get_width()) || at.y >= float(picture.get_height()))
        return float4(0.0);
    float4 read = picture.read(uint2(at));
    return float4(read.rgb * read.a, read.a);
}

fragment float4 plane_fragment(Varying in [[stage_in]], constant Plane& c [[buffer(0)]], texture2d<float> picture [[texture(0)]])
{
    float2 t = in.coordinate - 0.5;
    float2 weight = fract(t);
    float2 first = floor(t);
    float4 upper = mix(plane_tap(picture, first), plane_tap(picture, first + float2(1.0, 0.0)), weight.x);
    float4 lower = mix(plane_tap(picture, first + float2(0.0, 1.0)), plane_tap(picture, first + float2(1.0, 1.0)), weight.x);
    return mix(upper, lower, weight.y) * c.show.x;
}
)MSL";

void release(id& object)
{
    if (object)
        Msg<void()>::call(object, "release");
    object = nullptr;
}

// What an NSError says, for the reason a start failed.
std::string said(id error)
{
    return error ? utf8(Msg<id()>::call(error, "localizedDescription")) : std::string();
}

}

// --- The device -------------------------------------------------------------

std::unique_ptr<Device> Device::open(std::string& error)
{
    Pool const pool;
    id const device = MTLCreateSystemDefaultDevice();
    if (!device) {
        error = "the system has no Metal device";
        return nullptr;
    }
    std::unique_ptr<Device> made(new Device());
    made->m_device = device; // ours: Create gives it retained
    made->m_queue = Msg<id()>::call(device, "newCommandQueue");
    if (!made->m_queue) {
        error = "the Metal device gave no queue";
        return nullptr;
    }
    made->m_name = utf8(Msg<id()>::call(device, "name"));
    return made;
}

Device::~Device()
{
    release(m_queue);
    release(m_device);
}

// --- The compositor ---------------------------------------------------------

struct Compositor::Target {
    id texture = nullptr;
    int width = 0;
    int height = 0;
    bool drawn = false;
};

Compositor::Compositor(std::unique_ptr<Device> device)
    : m_device(std::move(device))
{
}

std::unique_ptr<Compositor> Compositor::create(std::unique_ptr<Device> device, std::string& error)
{
    if (!device) {
        if (error.empty())
            error = "no device";
        return nullptr;
    }
    std::unique_ptr<Compositor> compositor(new Compositor(std::move(device)));
    if (!compositor->start(error))
        return nullptr;
    return compositor;
}

bool Compositor::fail(std::string what)
{
    m_error = std::move(what);
    return false;
}

Object Compositor::make_pipeline(char const* vertex, char const* fragment, bool blend, bool premultiplied, std::string& error)
{
    id const vertex_function = Msg<id(id)>::call(m_library, "newFunctionWithName:", string(vertex));
    id const fragment_function = Msg<id(id)>::call(m_library, "newFunctionWithName:", string(fragment));
    id pipeline = nullptr;
    if (vertex_function && fragment_function) {
        id const descriptor = Msg<id()>::call(Msg<id()>::call(cls("MTLRenderPipelineDescriptor"), "alloc"), "init");
        Msg<void(id)>::call(descriptor, "setVertexFunction:", vertex_function);
        Msg<void(id)>::call(descriptor, "setFragmentFunction:", fragment_function);
        id const attachment = Msg<id(unsigned long)>::call(Msg<id()>::call(descriptor, "colorAttachments"), "objectAtIndexedSubscript:", 0);
        Msg<void(unsigned long)>::call(attachment, "setPixelFormat:", format_bgra8_unorm);
        if (blend) {
            Msg<void(BOOL)>::call(attachment, "setBlendingEnabled:", YES);
            Msg<void(unsigned long)>::call(attachment, "setSourceRGBBlendFactor:", premultiplied ? blend_one : blend_source_alpha);
            Msg<void(unsigned long)>::call(attachment, "setDestinationRGBBlendFactor:", blend_one_minus_source_alpha);
            Msg<void(unsigned long)>::call(attachment, "setSourceAlphaBlendFactor:", blend_one);
            Msg<void(unsigned long)>::call(attachment, "setDestinationAlphaBlendFactor:", blend_one_minus_source_alpha);
        }
        id problem = nullptr;
        pipeline = Msg<id(id, id*)>::call(m_device->device(), "newRenderPipelineStateWithDescriptor:error:", descriptor, &problem);
        if (!pipeline)
            error = "no pipeline for " + std::string(fragment) + ": " + said(problem);
        Msg<void()>::call(descriptor, "release");
    } else {
        error = "the shaders have no " + std::string(vertex_function ? fragment : vertex);
    }
    if (vertex_function)
        Msg<void()>::call(vertex_function, "release");
    if (fragment_function)
        Msg<void()>::call(fragment_function, "release");
    return pipeline;
}

bool Compositor::start(std::string& error)
{
    Pool const pool;
    id const device = m_device->device();
    id problem = nullptr;
    m_library = Msg<id(id, id, id*)>::call(device, "newLibraryWithSource:options:error:", string(shader_source), nullptr, &problem);
    if (!m_library) {
        error = "the shaders did not compile: " + said(problem);
        return false;
    }
    m_copy_pipeline = make_pipeline("quad_vertex", "picture_fragment", false, false, error);
    m_blend_pipeline = make_pipeline("quad_vertex", "picture_fragment", true, false, error);
    m_fill_pipeline = make_pipeline("quad_vertex", "fill_fragment", true, false, error);
    m_yuv_pipeline = make_pipeline("quad_vertex", "yuv_fragment", false, false, error);
    m_plane_pipeline = make_pipeline("plane_vertex", "plane_fragment", true, true, error);
    if (!m_copy_pipeline || !m_blend_pipeline || !m_fill_pipeline || !m_yuv_pipeline || !m_plane_pipeline)
        return false;

    // Both samplers stop at the picture's edge, which is what a new
    // descriptor says already.
    id const nearest = Msg<id()>::call(Msg<id()>::call(cls("MTLSamplerDescriptor"), "alloc"), "init");
    m_sampler = Msg<id(id)>::call(device, "newSamplerStateWithDescriptor:", nearest);
    Msg<void(unsigned long)>::call(nearest, "setMinFilter:", filter_linear);
    Msg<void(unsigned long)>::call(nearest, "setMagFilter:", filter_linear);
    m_smooth_sampler = Msg<id(id)>::call(device, "newSamplerStateWithDescriptor:", nearest);
    Msg<void()>::call(nearest, "release");
    if (!m_sampler || !m_smooth_sampler) {
        error = "no sampler";
        return false;
    }
    return true;
}

Compositor::~Compositor()
{
    Pool const pool;
    for (auto& [key, texture] : m_textures)
        release_texture(texture);
    release(m_sampler);
    release(m_smooth_sampler);
    release(m_copy_pipeline);
    release(m_blend_pipeline);
    release(m_fill_pipeline);
    release(m_yuv_pipeline);
    release(m_plane_pipeline);
    release(m_library);
}

// --- Textures ---------------------------------------------------------------

Object Compositor::make_image(unsigned long format, int width, int height, unsigned long usage)
{
    id const descriptor = Msg<id(unsigned long, unsigned long, unsigned long, BOOL)>::call(cls("MTLTextureDescriptor"),
        "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", format, static_cast<unsigned long>(width), static_cast<unsigned long>(height), NO);
    Msg<void(unsigned long)>::call(descriptor, "setUsage:", usage);
    return Msg<id(id)>::call(m_device->device(), "newTextureWithDescriptor:", descriptor);
}

void Compositor::release_texture(Texture& texture)
{
    if (texture.image) {
        --m_counts.textures;
        std::uint64_t bytes = static_cast<std::uint64_t>(texture.width) * static_cast<std::uint64_t>(texture.height) * (texture.yuv ? 1u : 4u);
        if (texture.yuv)
            bytes += static_cast<std::uint64_t>(texture.chroma_width) * static_cast<std::uint64_t>(texture.chroma_height) * 2u;
        m_counts.texture_bytes -= std::min(m_counts.texture_bytes, bytes);
    }
    release(texture.image);
    release(texture.chroma);
    texture = Texture {};
}

Compositor::Texture* Compositor::texture_for(Layer const& layer, bool& send_all)
{
    std::shared_ptr<void const> const owner = layer.yuv ? std::shared_ptr<void const>(layer.yuv) : std::shared_ptr<void const>(layer.picture);
    bool const yuv = layer.yuv != nullptr;
    int const width = yuv ? layer.yuv->width : layer.picture->width();
    int const height = yuv ? layer.yuv->height : layer.picture->height();
    Texture& texture = m_textures[owner.get()];
    // The same address is another picture when it has another owner or
    // another size: a picture that died and one made where it was.
    bool const same = texture.image && texture.yuv == yuv && texture.width == width && texture.height == height
        && !texture.owner.owner_before(owner) && !owner.owner_before(texture.owner);
    if (!same) {
        release_texture(texture);
        texture.yuv = yuv;
        texture.width = width;
        texture.height = height;
        texture.image = make_image(yuv ? format_r8_unorm : format_rgba8_unorm, width, height, usage_shader_read);
        if (yuv) {
            texture.chroma_width = layer.yuv->chroma_width;
            texture.chroma_height = layer.yuv->chroma_height;
            texture.chroma = make_image(format_rg8_unorm, texture.chroma_width, texture.chroma_height, usage_shader_read);
        }
        if (!texture.image || (yuv && !texture.chroma)) {
            release(texture.image);
            release(texture.chroma);
            m_textures.erase(owner.get());
            fail("the GPU gave no texture");
            return nullptr;
        }
        ++m_counts.textures;
        m_counts.texture_bytes += static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * (yuv ? 1u : 4u);
        if (yuv)
            m_counts.texture_bytes += static_cast<std::uint64_t>(texture.chroma_width) * static_cast<std::uint64_t>(texture.chroma_height) * 2u;
        texture.owner = owner;
    }
    send_all = texture.empty || (!yuv && texture.version != layer.version && layer.changed.is_empty());
    return &texture;
}

// Textures of pictures that are gone and were not drawn this frame.
void Compositor::forget_unused()
{
    for (auto it = m_textures.begin(); it != m_textures.end();) {
        if (it->second.used != m_counts.frames && it->second.owner.expired()) {
            release_texture(it->second);
            it = m_textures.erase(it);
        } else {
            ++it;
        }
    }
}

// --- Targets ----------------------------------------------------------------

Compositor::Target* Compositor::make_target(int width, int height)
{
    Pool const pool;
    if (width <= 0 || height <= 0 || static_cast<std::uint32_t>(std::max(width, height)) > m_device->largest_picture()) {
        fail("a target of no size, or one larger than the GPU takes");
        return nullptr;
    }
    id const texture = make_image(format_bgra8_unorm, width, height, usage_render_target | usage_shader_read);
    if (!texture) {
        fail("the GPU gave no target");
        return nullptr;
    }
    auto* const target = new Target();
    target->texture = texture;
    target->width = width;
    target->height = height;
    return target;
}

void Compositor::destroy_target(Target* target)
{
    if (!target)
        return;
    Pool const pool;
    release(target->texture);
    delete target;
}

Object Compositor::texture_of(Target const& target)
{
    return target.texture;
}

bool Compositor::render(FramePlan const& whole_plan, Target& target)
{
    Pool const pool;
    // A page's picture drawn on another device than this is taken as the
    // processor has it.
    auto const elsewhere = [this](Layer const& layer) {
        return layer.drawn && (!layer.drawn->on_gpu() || layer.drawn->on_gpu()->device != m_device.get() || layer.transform || !layer.dest.is_empty());
    };
    std::optional<FramePlan> fetched;
    if (std::any_of(whole_plan.layers.begin(), whole_plan.layers.end(), elsewhere)) {
        fetched = whole_plan;
        for (Layer& layer : fetched->layers) {
            if (!elsewhere(layer))
                continue;
            layer.picture = layer.drawn->software();
            layer.drawn = nullptr;
        }
    }
    FramePlan const& plan = fetched ? *fetched : whole_plan;
    auto const started = std::chrono::steady_clock::now();
    if (plan.width != target.width || plan.height != target.height)
        return fail("the plan is not the target's size");
    ++m_counts.frames;

    Rect const frame { 0, 0, plan.width, plan.height };
    auto const overlap = [](Rect const& a, Rect const& b) {
        int const x0 = std::max(a.x, b.x);
        int const y0 = std::max(a.y, b.y);
        return Rect { x0, y0, std::min(a.right(), b.right()) - x0, std::min(a.bottom(), b.bottom()) - y0 };
    };
    // Sends `part` of a picture to its texture, from rows `pitch` bytes
    // apart on the processor: Metal copies it before it returns.
    auto const send = [&](id texture, std::uint8_t const* bytes, std::size_t pitch, std::size_t pixel_bytes, Rect const& part) {
        Region const region { static_cast<unsigned long>(part.x), static_cast<unsigned long>(part.y), 0,
            static_cast<unsigned long>(part.width), static_cast<unsigned long>(part.height), 1 };
        std::uint8_t const* const from = bytes + static_cast<std::size_t>(part.y) * pitch + static_cast<std::size_t>(part.x) * pixel_bytes;
        Msg<void(Region, unsigned long, void const*, unsigned long)>::call(texture, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:", region, 0,
            from, pitch);
        ++m_counts.uploads;
        m_counts.uploaded_bytes += static_cast<std::uint64_t>(part.width) * static_cast<std::uint64_t>(part.height) * pixel_bytes;
    };

    // What is drawn: from a texture kept here, or from where a page's
    // thread drew it on this device (`there`, its size beside it).
    struct Drawn {
        Layer const* layer;
        Texture* texture;
        Rect scissor;
        id there = nullptr;
    };
    std::vector<Drawn> drawn;
    for (Layer const& layer : plan.layers) {
        Rect scissor = overlap(layer.clip, frame);
        if (layer.yuv)
            scissor = overlap(scissor, layer.dest);
        else if (layer.drawn)
            scissor = overlap(scissor, Rect { layer.x, layer.y, layer.drawn->width(), layer.drawn->height() });
        else if (layer.picture && !layer.transform)
            scissor = overlap(scissor, layer.dest.is_empty() ? Rect { layer.x, layer.y, layer.picture->width(), layer.picture->height() } : layer.dest);
        if (scissor.is_empty())
            continue;
        Texture* texture = nullptr;
        if (layer.yuv) {
            YuvPicture const& picture = *layer.yuv;
            if (picture.width <= 0 || picture.height <= 0 || picture.chroma_width <= 0 || picture.chroma_height <= 0)
                continue; // not a picture
            if (!picture.have_planes())
                continue; // nothing to show of it
            if (static_cast<std::uint32_t>(std::max(picture.width, picture.height)) > m_device->largest_picture())
                return fail("a picture is larger than the GPU takes");
            bool send_all = false;
            texture = texture_for(layer, send_all);
            if (!texture)
                return false;
            bool const seen = texture->used == m_counts.frames;
            texture->used = m_counts.frames;
            if (!seen && send_all) {
                send(texture->image, picture.luma.data(), static_cast<std::size_t>(picture.width), 1, Rect { 0, 0, picture.width, picture.height });
                send(texture->chroma, picture.chroma.data(), static_cast<std::size_t>(picture.chroma_width) * 2u, 2,
                    Rect { 0, 0, picture.chroma_width, picture.chroma_height });
                texture->empty = false;
            }
        } else if (layer.drawn) {
            // Read where it is: nothing is sent, and the plan holds it
            // until the frame is done.
            ++m_counts.drawn_there;
            drawn.push_back(Drawn { &layer, nullptr, scissor, reinterpret_cast<id>(layer.drawn->on_gpu()->view) });
            continue;
        } else if (layer.picture) {
            if (layer.picture->width() <= 0 || layer.picture->height() <= 0)
                continue;
            if (static_cast<std::uint32_t>(std::max(layer.picture->width(), layer.picture->height())) > m_device->largest_picture())
                return fail("a picture is larger than the GPU takes");
            bool send_all = false;
            texture = texture_for(layer, send_all);
            if (!texture)
                return false;
            // Drawn twice in a frame, a picture is sent once.
            bool const seen = texture->used == m_counts.frames;
            texture->used = m_counts.frames;
            if (!seen && (send_all || texture->version != layer.version)) {
                Rect const whole { 0, 0, texture->width, texture->height };
                Rect const part = send_all ? whole : overlap(layer.changed, whole);
                if (!part.is_empty()) {
                    send(texture->image, layer.picture->pixels().data(), static_cast<std::size_t>(layer.picture->width()) * 4u, 4, part);
                    texture->empty = false;
                }
                texture->version = layer.version;
            }
        }
        drawn.push_back(Drawn { &layer, texture, scissor, nullptr });
    }

    id const commands = Msg<id()>::call(m_device->queue(), "commandBuffer");
    id const pass = Msg<id()>::call(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
    id const attachment = Msg<id(unsigned long)>::call(Msg<id()>::call(pass, "colorAttachments"), "objectAtIndexedSubscript:", 0);
    // The whole target is drawn again: what it held is not kept.
    Msg<void(id)>::call(attachment, "setTexture:", target.texture);
    Msg<void(unsigned long)>::call(attachment, "setLoadAction:", load_clear);
    Msg<void(unsigned long)>::call(attachment, "setStoreAction:", store_store);
    Msg<void(ClearColor)>::call(attachment, "setClearColor:",
        ClearColor { plan.background.r / 255.0, plan.background.g / 255.0, plan.background.b / 255.0, 1.0 });
    id const encoder = commands ? Msg<id(id)>::call(commands, "renderCommandEncoderWithDescriptor:", pass) : nullptr;
    if (!encoder)
        return fail("no frame could be begun");
    Msg<void(Viewport)>::call(encoder, "setViewport:", Viewport { 0, 0, static_cast<double>(target.width), static_cast<double>(target.height), 0, 1 });
    float const to_clip_x = 2.0f / static_cast<float>(plan.width);
    float const to_clip_y = 2.0f / static_cast<float>(plan.height);
    id bound = nullptr;
    auto const constants_are = [&](void const* bytes, std::size_t size) {
        Msg<void(void const*, unsigned long, unsigned long)>::call(encoder, "setVertexBytes:length:atIndex:", bytes, size, 0);
        Msg<void(void const*, unsigned long, unsigned long)>::call(encoder, "setFragmentBytes:length:atIndex:", bytes, size, 0);
    };
    for (Drawn const& one : drawn) {
        Layer const& layer = *one.layer;
        bool const plane = one.texture && !one.texture->yuv && layer.transform.has_value();
        bool const scaled = one.texture && !plane && !layer.dest.is_empty();
        bool const yuv = one.texture && one.texture->yuv;
        id const pipeline = yuv ? m_yuv_pipeline
            : plane ? m_plane_pipeline
            : one.there ? m_copy_pipeline
            : !one.texture ? m_fill_pipeline
            : layer.blend && !scaled ? m_blend_pipeline
            : m_copy_pipeline;
        if (pipeline != bound) {
            Msg<void(id)>::call(encoder, "setRenderPipelineState:", pipeline);
            bound = pipeline;
        }
        Msg<void(Scissor)>::call(encoder, "setScissorRect:",
            Scissor { static_cast<unsigned long>(one.scissor.x), static_cast<unsigned long>(one.scissor.y),
                static_cast<unsigned long>(one.scissor.width), static_cast<unsigned long>(one.scissor.height) });
        if (plane) {
            // The picture half a pixel past its edges each way, where the
            // shader reads transparency in: the plane's edges come out
            // smooth however it is turned.
            std::array<double, 9> const& h = *layer.transform;
            PlaneConstants constants {};
            for (std::size_t row = 0; row < 3; ++row)
                for (std::size_t column = 0; column < 3; ++column)
                    constants.rows[row][column] = static_cast<float>(h[row * 3 + column]);
            constants.source[0] = -0.5f;
            constants.source[1] = -0.5f;
            constants.source[2] = static_cast<float>(one.texture->width) + 0.5f;
            constants.source[3] = static_cast<float>(one.texture->height) + 0.5f;
            constants.scale[0] = to_clip_x;
            constants.scale[1] = to_clip_y;
            constants.scale[2] = 1.0f / static_cast<float>(one.texture->width);
            constants.scale[3] = 1.0f / static_cast<float>(one.texture->height);
            constants.show[0] = std::clamp(layer.opacity, 0.0f, 1.0f);
            constants_are(&constants, sizeof constants);
            Msg<void(id, unsigned long)>::call(encoder, "setFragmentTexture:atIndex:", one.texture->image, 0);
            Msg<void(unsigned long, unsigned long, unsigned long)>::call(encoder, "drawPrimitives:vertexStart:vertexCount:", primitive_triangle_strip, 0, 4);
            continue;
        }
        Rect const box = scaled ? layer.dest
            : one.there ? Rect { layer.x, layer.y, layer.drawn->width(), layer.drawn->height() }
            : one.texture ? Rect { layer.x, layer.y, one.texture->width, one.texture->height }
            : one.scissor;
        QuadConstants constants {};
        constants.dest[0] = static_cast<float>(box.x) * to_clip_x - 1;
        constants.dest[1] = static_cast<float>(box.y) * to_clip_y - 1;
        constants.dest[2] = static_cast<float>(box.right()) * to_clip_x - 1;
        constants.dest[3] = static_cast<float>(box.bottom()) * to_clip_y - 1;
        constants.source[2] = 1;
        constants.source[3] = 1;
        if (yuv) {
            // The color differences are sited with the left one of the two
            // luma pixels they cover, and midway between the two rows: half
            // a luma pixel to the right of where their own picture has them.
            YuvConstants whole {};
            whole.quad = constants;
            float const across = static_cast<float>(one.texture->width);
            float const down = static_cast<float>(one.texture->height);
            whole.within[0] = 0.5f / across;
            whole.within[1] = 0.5f / down;
            whole.within[2] = (across - 0.5f) / across;
            whole.within[3] = (down - 0.5f) / down;
            whole.quad.color[0] = 0.5f / across;
            whole.quad.color[1] = 0.5f / across;
            whole.quad.color[2] = 0.5f / down;
            std::memcpy(whole.to_rgb, layer.yuv->to_rgb, sizeof whole.to_rgb);
            constants_are(&whole, sizeof whole);
            Msg<void(id, unsigned long)>::call(encoder, "setFragmentTexture:atIndex:", one.texture->image, 0);
            Msg<void(id, unsigned long)>::call(encoder, "setFragmentTexture:atIndex:", one.texture->chroma, 1);
            Msg<void(id, unsigned long)>::call(encoder, "setFragmentSamplerState:atIndex:", m_smooth_sampler, 0);
            Msg<void(unsigned long, unsigned long, unsigned long)>::call(encoder, "drawPrimitives:vertexStart:vertexCount:", primitive_triangle_strip, 0, 4);
            continue;
        }
        if (one.there) {
            // A page's own picture: opaque, a pixel of it to a pixel here.
            constants.color[0] = constants.color[1] = constants.color[2] = constants.color[3] = 1;
            Msg<void(id, unsigned long)>::call(encoder, "setFragmentTexture:atIndex:", one.there, 0);
            Msg<void(id, unsigned long)>::call(encoder, "setFragmentSamplerState:atIndex:", m_sampler, 0);
        } else if (one.texture) {
            constants.color[0] = constants.color[1] = constants.color[2] = constants.color[3] = 1;
            Msg<void(id, unsigned long)>::call(encoder, "setFragmentTexture:atIndex:", one.texture->image, 0);
            Msg<void(id, unsigned long)>::call(encoder, "setFragmentSamplerState:atIndex:", scaled ? m_smooth_sampler : m_sampler, 0);
        } else {
            constants.color[0] = static_cast<float>(layer.color.r) / 255.0f;
            constants.color[1] = static_cast<float>(layer.color.g) / 255.0f;
            constants.color[2] = static_cast<float>(layer.color.b) / 255.0f;
            constants.color[3] = static_cast<float>(layer.color.a) / 255.0f;
        }
        constants_are(&constants, sizeof constants);
        Msg<void(unsigned long, unsigned long, unsigned long)>::call(encoder, "drawPrimitives:vertexStart:vertexCount:", primitive_triangle_strip, 0, 4);
    }
    Msg<void()>::call(encoder, "endEncoding");
#if defined(__x86_64__)
    // Where the GPU has memory of its own the processor's copy of the
    // target is brought up to date, for read_back.
    if (id const blit = Msg<id()>::call(commands, "blitCommandEncoder")) {
        Msg<void(id)>::call(blit, "synchronizeResource:", target.texture);
        Msg<void()>::call(blit, "endEncoding");
    }
#endif
    Msg<void()>::call(commands, "commit");
    Msg<void()>::call(commands, "waitUntilCompleted");
    bool done = true;
    if (id const problem = Msg<id()>::call(commands, "error"))
        done = fail("the GPU did not draw the frame: " + said(problem));
    target.drawn = target.drawn || done;
    forget_unused();
    double const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    m_counts.last_render_ms = ms;
    m_counts.render_ms += ms;
    return done;
}

bool Compositor::read_back(Target& target, Bitmap& into)
{
    Pool const pool;
    if (!target.drawn)
        return fail("nothing was drawn into the target");
    if (into.width() != target.width || into.height() != target.height)
        into = Bitmap(target.width, target.height);
    std::uint8_t* const to = into.writable_pixels().data();
    std::size_t const bytes = static_cast<std::size_t>(target.width) * static_cast<std::size_t>(target.height) * 4u;
    Region const region { 0, 0, 0, static_cast<unsigned long>(target.width), static_cast<unsigned long>(target.height), 1 };
    Msg<void(void*, unsigned long, Region, unsigned long)>::call(target.texture, "getBytes:bytesPerRow:fromRegion:mipmapLevel:", to,
        static_cast<unsigned long>(target.width) * 4u, region, 0);
    // The target is blue first, a Bitmap red first, and opaque.
    for (std::size_t i = 0; i < bytes; i += 4) {
        std::swap(to[i + 0], to[i + 2]);
        to[i + 3] = 255;
    }
    return true;
}

bool Compositor::show(Target& target, Object drawable)
{
    Pool const pool;
    if (!drawable || !target.drawn)
        return fail("nothing to show, or nowhere to show it");
    id const onto = Msg<id()>::call(drawable, "texture");
    if (!onto || Msg<unsigned long()>::call(onto, "width") != static_cast<unsigned long>(target.width)
        || Msg<unsigned long()>::call(onto, "height") != static_cast<unsigned long>(target.height))
        return fail("the window's picture is not the frame's size");
    id const commands = Msg<id()>::call(m_device->queue(), "commandBuffer");
    id const blit = commands ? Msg<id()>::call(commands, "blitCommandEncoder") : nullptr;
    if (!blit)
        return fail("no copy to the window could be begun");
    struct Origin {
        unsigned long x, y, z;
    };
    struct Size {
        unsigned long width, height, depth;
    };
    Msg<void(id, unsigned long, unsigned long, Origin, Size, id, unsigned long, unsigned long, Origin)>::call(blit,
        "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:",
        target.texture, 0, 0, Origin { 0, 0, 0 }, Size { static_cast<unsigned long>(target.width), static_cast<unsigned long>(target.height), 1 },
        onto, 0, 0, Origin { 0, 0, 0 });
    Msg<void()>::call(blit, "endEncoding");
    Msg<void(id)>::call(commands, "presentDrawable:", drawable);
    Msg<void()>::call(commands, "commit");
    return true;
}

}
