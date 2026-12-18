#include "bindings/WebGL.h"

#include <algorithm>
#include <cstring>

// The methods WebGL2RenderingContext has beyond WebGLRenderingContext's:
// 3D textures and immutable storage, framebuffers read and drawn apart,
// queries, samplers, syncs, transform feedback, uniform buffers and vertex
// array objects.

namespace sashfold::bindings::webgl {

using namespace gpu::gl;

namespace {

bool own(Call& c, gl::Object const* object)
{
    if (c.failed || !object)
        return false;
    if (object->context != c.gl.id()) {
        c.error(GL_INVALID_OPERATION, "the object belongs to another context");
        return false;
    }
    return true;
}

bool is_live(Call& c, gl::Object const* object)
{
    return !c.failed && object && object->context == c.gl.id() && !object->deleted;
}

// A sequence<GLenum> or sequence<GLuint>.
std::optional<std::vector<std::uint32_t>> enums_of(Call& c, js::Value const& value)
{
    std::optional<std::vector<std::int32_t>> const numbers = ints_of(c, value, true);
    if (!numbers)
        return std::nullopt;
    std::vector<std::uint32_t> out(numbers->size());
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<std::uint32_t>((*numbers)[i]);
    return out;
}

std::optional<std::vector<std::string>> strings_of(Call& c, js::Value const& value)
{
    if (!value.is_object()) {
        c.type_error("the value is not a sequence of strings.");
        return std::nullopt;
    }
    std::optional<std::vector<js::Value>> const list = c.interp.iterable_to_list(value);
    if (!list) {
        c.failed = true;
        return std::nullopt;
    }
    std::vector<std::string> out;
    for (js::Value const& element : *list) {
        std::optional<std::string> text = c.in.to_utf8(element);
        if (!text) {
            c.failed = true;
            return std::nullopt;
        }
        out.push_back(std::move(*text));
    }
    return out;
}

// texImage3D and texSubImage3D.
Native tex_image_3d(Call& c, bool sub)
{
    std::uint32_t const target = c.u(0);
    std::int32_t const level = c.i(1);
    std::uint32_t const internal_format = sub ? 0 : c.u(2);
    std::int32_t const x = sub ? c.i(2) : 0;
    std::int32_t const y = sub ? c.i(3) : 0;
    std::int32_t const z = sub ? c.i(4) : 0;
    std::size_t const at = sub ? 5 : 3;
    std::int32_t const width = c.i(at);
    std::int32_t const height = c.i(at + 1);
    std::int32_t const depth = c.i(at + 2);
    std::int32_t const border = sub ? 0 : c.i(6);
    std::uint32_t const format = c.u(sub ? 8 : 7);
    std::uint32_t const type = c.u(sub ? 9 : 8);
    std::size_t const data_at = sub ? 10 : 9;
    js::Value const pixels = c.arg(data_at);
    if (c.failed)
        return std::nullopt;
    if (pixels.is_number()) {
        c.gl.tex_image_from_buffer(sub, true, target, level, internal_format, x, y, z, width, height, depth, border, format, type, c.wide(data_at));
        return ok();
    }
    if (pixels.is_null() || pixels.is_undefined()) {
        if (c.gl.unpack_buffer_bound()) {
            c.error(GL_INVALID_OPERATION, "a buffer is bound to PIXEL_UNPACK_BUFFER");
            return ok();
        }
        if (sub)
            return c.type_error("the pixels are not of type 'ArrayBufferView'.");
        c.gl.tex_image_3d(target, level, internal_format, width, height, depth, border, format, type, Bytes::none());
        return ok();
    }
    View view = view_of(pixels);
    if (!view.found || (!view.is_array && dynamic_cast<js::DataViewObject*>(pixels.as_object()) == nullptr)) {
        TexturePicture picture;
        if (!source_picture_of(c, pixels, picture))
            return c.failed ? Native(std::nullopt) : ok();
        if (c.gl.unpack_buffer_bound()) {
            c.error(GL_INVALID_OPERATION, "a buffer is bound to PIXEL_UNPACK_BUFFER");
            return ok();
        }
        if (width != picture.width || height != picture.height) {
            // The call's size is the picture's here; anything else is cut
            // by the pixel store's skips, which a 3D picture has no rows for.
            if (width < 0 || height < 0 || width > picture.width || height > picture.height) {
                c.error(width < 0 || height < 0 ? GL_INVALID_VALUE : GL_INVALID_OPERATION, "the size is not within the picture");
                return ok();
            }
        }
        Picture const whole { picture.width, picture.height, picture.pixels->data(), picture.premultiplied, picture.as_is };
        if (sub)
            c.gl.tex_sub_image_3d(target, level, x, y, z, format, type, whole);
        else
            c.gl.tex_image_3d(target, level, internal_format, depth, format, type, whole);
        return ok();
    }
    if (c.args.size() > data_at + 1 && !sub_view(c, view, data_at + 1, 99))
        return c.failed ? Native(std::nullopt) : ok();
    if (!pixel_view_matches(type, view, true)) {
        if (sub)
            c.gl.tex_sub_image_3d(target, level, x, y, z, 0, 0, 0, format, type, Bytes::of(view.data, 0));
        else
            c.gl.tex_image_3d(target, level, internal_format, 0, 0, 0, border, format, type, Bytes::none());
        if (!c.gl.has_messages())
            c.error(GL_INVALID_OPERATION, "the array is not of the type the pixels' type takes");
        return ok();
    }
    if (sub)
        c.gl.tex_sub_image_3d(target, level, x, y, z, width, height, depth, format, type, Bytes::of(view.data, view.size));
    else
        c.gl.tex_image_3d(target, level, internal_format, width, height, depth, border, format, type, Bytes::of(view.data, view.size));
    return ok();
}

Native compressed_tex_image_3d(Call& c, bool sub)
{
    std::uint32_t const target = c.u(0);
    std::int32_t const level = c.i(1);
    std::uint32_t const internal_format = sub ? 0 : c.u(2);
    std::int32_t const x = sub ? c.i(2) : 0;
    std::int32_t const y = sub ? c.i(3) : 0;
    std::int32_t const z = sub ? c.i(4) : 0;
    std::size_t const at = sub ? 5 : 3;
    std::int32_t const width = c.i(at);
    std::int32_t const height = c.i(at + 1);
    std::int32_t const depth = c.i(at + 2);
    std::int32_t const border = sub ? 0 : c.i(6);
    std::uint32_t const format = sub ? c.u(8) : 0;
    std::size_t const data_at = sub ? 9 : 7;
    js::Value const data = c.arg(data_at);
    if (c.failed)
        return std::nullopt;
    Bytes bytes;
    static std::uint8_t const nothing = 0;
    if (data.is_number()) {
        std::int32_t const size = c.i(data_at);
        std::int64_t const offset = c.wide(data_at + 1);
        if (c.failed)
            return std::nullopt;
        std::shared_ptr<Buffer> const& buffer = c.gl.bound_buffer(GL_PIXEL_UNPACK_BUFFER);
        if (!buffer) {
            c.error(GL_INVALID_OPERATION, "no buffer is bound to PIXEL_UNPACK_BUFFER");
            return ok();
        }
        if (offset < 0 || size < 0 || static_cast<std::uint64_t>(offset) + static_cast<std::uint64_t>(size) > buffer->data.size()) {
            c.error(GL_INVALID_OPERATION, "the blocks reach past the buffer's end");
            return ok();
        }
        bytes = Bytes::of(buffer->data.data() + offset, static_cast<std::size_t>(size));
    } else {
        View view = view_of(data);
        if (!view.found || (!view.is_array && dynamic_cast<js::DataViewObject*>(data.as_object()) == nullptr))
            return c.type_error("the data is not of type 'ArrayBufferView'.");
        if (c.args.size() > data_at + 1 && !sub_view(c, view, data_at + 1, data_at + 2))
            return c.failed ? Native(std::nullopt) : ok();
        if (c.gl.unpack_buffer_bound()) {
            c.error(GL_INVALID_OPERATION, "a buffer is bound to PIXEL_UNPACK_BUFFER");
            return ok();
        }
        bytes = Bytes::of(view.size ? view.data : &nothing, view.size);
    }
    if (sub)
        c.gl.compressed_tex_sub_image(true, target, level, x, y, z, width, height, depth, format, bytes);
    else
        c.gl.compressed_tex_image(true, target, level, internal_format, width, height, depth, border, bytes);
    return ok();
}

// clearBufferfv, clearBufferiv and clearBufferuiv.
template<int K>
Native clear_buffer(Call& c)
{
    std::uint32_t const buffer = c.u(0);
    std::int32_t const draw_buffer = c.i(1);
    std::vector<std::uint32_t> bits;
    if (K == 0) {
        std::optional<std::vector<float>> const values = floats_of(c, c.arg(2));
        if (!values)
            return std::nullopt;
        bits.resize(values->size());
        if (!bits.empty())
            std::memcpy(bits.data(), values->data(), bits.size() * 4);
    } else {
        std::optional<std::vector<std::int32_t>> const values = ints_of(c, c.arg(2), K == 2);
        if (!values)
            return std::nullopt;
        bits.resize(values->size());
        if (!bits.empty())
            std::memcpy(bits.data(), values->data(), bits.size() * 4);
    }
    std::uint32_t const offset = c.has(3) ? c.u(3) : 0;
    if (c.failed)
        return std::nullopt;
    if (offset > bits.size()) {
        c.error(GL_INVALID_VALUE, "the offset is past the values");
        return ok();
    }
    c.gl.clear_buffer(buffer, draw_buffer, K, std::span<std::uint32_t const>(bits.data() + offset, bits.size() - offset));
    return ok();
}

template<int K>
Native vertex_attrib_integers(Call& c)
{
    std::uint32_t const index = c.u(0);
    std::array<std::uint32_t, 4> bits {};
    for (std::size_t n = 0; n < 4; ++n)
        bits[n] = K == 1 ? static_cast<std::uint32_t>(c.i(n + 1)) : c.u(n + 1);
    if (c.failed)
        return std::nullopt;
    c.gl.vertex_attrib(index, K, bits);
    return ok();
}

template<int K>
Native vertex_attrib_integer_list(Call& c)
{
    std::uint32_t const index = c.u(0);
    std::optional<std::vector<std::int32_t>> const values = ints_of(c, c.arg(1), K == 2);
    if (!values)
        return std::nullopt;
    if (values->size() < 4) {
        c.error(GL_INVALID_VALUE, "too few values");
        return ok();
    }
    std::array<std::uint32_t, 4> bits {};
    for (std::size_t n = 0; n < 4; ++n)
        bits[n] = static_cast<std::uint32_t>((*values)[n]);
    c.gl.vertex_attrib(index, K, bits);
    return ok();
}

}

void install_webgl2_calls(Realm::Internals& in, js::Object& p)
{
#define CALL(name, length, lost, ...) method(in, p, name, length, [](Call& c) -> Native { __VA_ARGS__ }, lost)
    CALL("copyBufferSubData", 5, Lost::Undefined,
        std::uint32_t const from = c.u(0); std::uint32_t const to = c.u(1);
        std::int64_t const read = c.wide(2); std::int64_t const write = c.wide(3); std::int64_t const size = c.wide(4);
        c.gl.copy_buffer_sub_data(from, to, read, write, size);
        return ok(););
    CALL("getBufferSubData", 3, Lost::Undefined,
        std::uint32_t const target = c.u(0);
        std::int64_t const offset = c.wide(1);
        if (c.failed)
            return std::nullopt;
        View view = view_of(c.arg(2));
        if (!view.found || (!view.is_array && dynamic_cast<js::DataViewObject*>(c.arg(2).as_object()) == nullptr))
            return c.type_error("parameter 3 is not of type 'ArrayBufferView'.");
        if (!sub_view(c, view, 3, 4))
            return c.failed ? Native(std::nullopt) : ok();
        static std::uint8_t nothing = 0;
        c.gl.get_buffer_sub_data(target, offset, view.size ? view.data : &nothing, view.size);
        return ok(););
    CALL("blitFramebuffer", 10, Lost::Undefined,
        std::int32_t v[8];
        for (std::size_t i = 0; i < 8; ++i)
            v[i] = c.i(i);
        std::uint32_t const mask = c.u(8); std::uint32_t const filter = c.u(9);
        c.gl.blit_framebuffer(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], mask, filter);
        return ok(););
    CALL("framebufferTextureLayer", 5, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::uint32_t const attachment = c.u(1);
        auto texture = c.object<Texture>(2, Kind::Texture, true);
        std::int32_t const level = c.i(3); std::int32_t const layer = c.i(4);
        if (!c.failed)
            c.gl.framebuffer_texture_layer(target, attachment, std::move(texture), level, layer);
        return ok(););
    CALL("invalidateFramebuffer", 2, Lost::Undefined,
        std::uint32_t const target = c.u(0);
        auto const attachments = enums_of(c, c.arg(1));
        if (!attachments)
            return std::nullopt;
        c.gl.invalidate_framebuffer(target, *attachments, false, 0, 0, 0, 0);
        return ok(););
    CALL("invalidateSubFramebuffer", 6, Lost::Undefined,
        std::uint32_t const target = c.u(0);
        auto const attachments = enums_of(c, c.arg(1));
        if (!attachments)
            return std::nullopt;
        std::int32_t const x = c.i(2); std::int32_t const y = c.i(3); std::int32_t const w = c.i(4); std::int32_t const h = c.i(5);
        c.gl.invalidate_framebuffer(target, *attachments, true, x, y, w, h);
        return ok(););
    CALL("readBuffer", 1, Lost::Undefined, c.gl.read_buffer(c.u(0)); return ok(););
    CALL("getInternalformatParameter", 3, Lost::Null,
        std::uint32_t const target = c.u(0); std::uint32_t const format = c.u(1); std::uint32_t const name = c.u(2);
        return to_js(c, c.gl.get_internalformat_parameter(target, format, name)););
    CALL("renderbufferStorageMultisample", 5, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::int32_t const samples = c.i(1); std::uint32_t const format = c.u(2);
        std::int32_t const w = c.i(3); std::int32_t const h = c.i(4);
        c.gl.renderbuffer_storage(target, samples, format, w, h, true);
        return ok(););
    CALL("texStorage2D", 5, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::int32_t const levels = c.i(1); std::uint32_t const format = c.u(2);
        std::int32_t const w = c.i(3); std::int32_t const h = c.i(4);
        c.gl.tex_storage_2d(target, levels, format, w, h);
        return ok(););
    CALL("texStorage3D", 6, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::int32_t const levels = c.i(1); std::uint32_t const format = c.u(2);
        std::int32_t const w = c.i(3); std::int32_t const h = c.i(4); std::int32_t const d = c.i(5);
        if (target != GL_TEXTURE_3D && target != GL_TEXTURE_2D_ARRAY)
            c.error(GL_INVALID_ENUM, "not a 3D texture target");
        else
            c.gl.tex_storage_3d(target, levels, format, w, h, d);
        return ok(););
    method(in, p, "texImage3D", 10, [](Call& c) -> Native { return tex_image_3d(c, false); });
    method(in, p, "texSubImage3D", 11, [](Call& c) -> Native { return tex_image_3d(c, true); });
    CALL("copyTexSubImage3D", 9, Lost::Undefined,
        std::uint32_t const target = c.u(0);
        std::int32_t v[8];
        for (std::size_t i = 0; i < 8; ++i)
            v[i] = c.i(i + 1);
        c.gl.copy_tex_sub_image_3d(target, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
        return ok(););
    method(in, p, "compressedTexImage3D", 8, [](Call& c) -> Native { return compressed_tex_image_3d(c, false); });
    method(in, p, "compressedTexSubImage3D", 10, [](Call& c) -> Native { return compressed_tex_image_3d(c, true); });
    CALL("getFragDataLocation", 2, Lost::MinusOne,
        auto const program = c.object<Program>(0, Kind::Program, false);
        std::string const name = c.text(1);
        if (!valid(c, program))
            return js::Value::number(-1);
        return js::Value::number(c.gl.get_frag_data_location(*program, name)););
    method(in, p, "vertexAttribI4i", 5, vertex_attrib_integers<1>);
    method(in, p, "vertexAttribI4ui", 5, vertex_attrib_integers<2>);
    method(in, p, "vertexAttribI4iv", 2, vertex_attrib_integer_list<1>);
    method(in, p, "vertexAttribI4uiv", 2, vertex_attrib_integer_list<2>);
    CALL("vertexAttribIPointer", 5, Lost::Undefined,
        std::uint32_t const index = c.u(0); std::int32_t const size = c.i(1); std::uint32_t const type = c.u(2);
        std::int32_t const stride = c.i(3); std::int64_t const offset = c.wide(4);
        c.gl.vertex_attrib_pointer(index, size, type, false, stride, offset, true);
        return ok(););
    CALL("vertexAttribDivisor", 2, Lost::Undefined,
        std::uint32_t const index = c.u(0); std::uint32_t const divisor = c.u(1);
        c.gl.vertex_attrib_divisor(index, divisor);
        return ok(););
    CALL("drawArraysInstanced", 4, Lost::Undefined,
        std::uint32_t const mode = c.u(0); std::int32_t const first = c.i(1); std::int32_t const count = c.i(2); std::int32_t const instances = c.i(3);
        c.gl.draw_arrays(mode, first, count, instances, true);
        return ok(););
    CALL("drawElementsInstanced", 5, Lost::Undefined,
        std::uint32_t const mode = c.u(0); std::int32_t const count = c.i(1); std::uint32_t const type = c.u(2); std::int64_t const offset = c.wide(3);
        std::int32_t const instances = c.i(4);
        c.gl.draw_elements(mode, count, type, offset, instances, true);
        return ok(););
    CALL("drawRangeElements", 6, Lost::Undefined,
        std::uint32_t const mode = c.u(0); std::uint32_t const start = c.u(1); std::uint32_t const end = c.u(2); std::int32_t const count = c.i(3);
        std::uint32_t const type = c.u(4); std::int64_t const offset = c.wide(5);
        c.gl.draw_range_elements(mode, start, end, count, type, offset);
        return ok(););
    CALL("drawBuffers", 1, Lost::Undefined,
        auto const buffers = enums_of(c, c.arg(0));
        if (!buffers)
            return std::nullopt;
        c.gl.draw_buffers(*buffers);
        return ok(););
    method(in, p, "clearBufferfv", 3, clear_buffer<0>);
    method(in, p, "clearBufferiv", 3, clear_buffer<1>);
    method(in, p, "clearBufferuiv", 3, clear_buffer<2>);
    CALL("clearBufferfi", 4, Lost::Undefined,
        std::uint32_t const buffer = c.u(0); std::int32_t const draw_buffer = c.i(1); float const depth = c.f(2); std::int32_t const stencil = c.i(3);
        c.gl.clear_buffer_depth_stencil(buffer, draw_buffer, depth, stencil);
        return ok(););

    CALL("createQuery", 0, Lost::Null, return wrap(c.in, c.self, Kind::Query, c.gl.create_query()););
    CALL("deleteQuery", 1, Lost::Undefined,
        auto const object = c.object<Query>(0, Kind::Query, true);
        if (own(c, object.get()))
            c.gl.delete_query(object);
        return ok(););
    CALL("isQuery", 1, Lost::False,
        auto const object = c.object<Query>(0, Kind::Query, true);
        return js::Value::boolean(is_live(c, object.get()) && object->target != 0););
    CALL("beginQuery", 2, Lost::Undefined,
        std::uint32_t const target = c.u(0);
        auto query = c.object<Query>(1, Kind::Query, false);
        if (!c.failed)
            c.gl.begin_query(target, std::move(query));
        return ok(););
    CALL("endQuery", 1, Lost::Undefined,
        c.gl.end_query(c.u(0));
        await_turn(c.in, c.self);
        return ok(););
    CALL("getQuery", 2, Lost::Null,
        std::uint32_t const target = c.u(0); std::uint32_t const name = c.u(1);
        return to_js(c, c.gl.get_query(target, name)););
    CALL("getQueryParameter", 2, Lost::Null,
        auto const query = c.object<Query>(0, Kind::Query, false);
        std::uint32_t const name = c.u(1);
        if (!valid(c, query))
            return js::Value::null();
        return to_js(c, c.gl.get_query_parameter(*query, name)););

    CALL("createSampler", 0, Lost::Null, return wrap(c.in, c.self, Kind::Sampler, c.gl.create_sampler()););
    CALL("deleteSampler", 1, Lost::Undefined,
        auto const object = c.object<Sampler>(0, Kind::Sampler, true);
        if (own(c, object.get()))
            c.gl.delete_sampler(object);
        return ok(););
    CALL("isSampler", 1, Lost::False,
        auto const object = c.object<Sampler>(0, Kind::Sampler, true);
        return js::Value::boolean(is_live(c, object.get())););
    CALL("bindSampler", 2, Lost::Undefined,
        std::uint32_t const unit = c.u(0);
        auto sampler = c.object<Sampler>(1, Kind::Sampler, true);
        if (!c.failed)
            c.gl.bind_sampler(unit, std::move(sampler));
        return ok(););
    CALL("samplerParameteri", 3, Lost::Undefined,
        auto const sampler = c.object<Sampler>(0, Kind::Sampler, false);
        std::uint32_t const name = c.u(1); std::int32_t const value = c.i(2);
        if (valid(c, sampler))
            c.gl.sampler_parameter(*sampler, name, value, false);
        return ok(););
    CALL("samplerParameterf", 3, Lost::Undefined,
        auto const sampler = c.object<Sampler>(0, Kind::Sampler, false);
        std::uint32_t const name = c.u(1); float const value = c.f(2);
        if (valid(c, sampler))
            c.gl.sampler_parameter(*sampler, name, static_cast<double>(value), true);
        return ok(););
    CALL("getSamplerParameter", 2, Lost::Null,
        auto const sampler = c.object<Sampler>(0, Kind::Sampler, false);
        std::uint32_t const name = c.u(1);
        if (!valid(c, sampler))
            return js::Value::null();
        return to_js(c, c.gl.get_sampler_parameter(*sampler, name)););

    CALL("fenceSync", 2, Lost::Null,
        std::uint32_t const condition = c.u(0); std::uint32_t const flags = c.u(1);
        std::shared_ptr<Sync> sync = c.gl.fence_sync(condition, flags);
        await_turn(c.in, c.self);
        return wrap(c.in, c.self, Kind::Sync, std::move(sync)););
    CALL("isSync", 1, Lost::False,
        auto const object = c.object<Sync>(0, Kind::Sync, true);
        return js::Value::boolean(is_live(c, object.get())););
    CALL("deleteSync", 1, Lost::Undefined,
        auto const object = c.object<Sync>(0, Kind::Sync, true);
        if (own(c, object.get()))
            c.gl.delete_sync(object);
        return ok(););
    CALL("clientWaitSync", 3, Lost::Zero,
        auto const sync = c.object<Sync>(0, Kind::Sync, false);
        std::uint32_t const flags = c.u(1); std::int64_t const timeout = c.wide(2);
        if (!valid(c, sync))
            return js::Value::number(GL_WAIT_FAILED);
        return js::Value::number(c.gl.client_wait_sync(*sync, flags, timeout < 0 ? ~std::uint64_t { 0 } : static_cast<std::uint64_t>(timeout))););
    CALL("waitSync", 3, Lost::Undefined,
        auto const sync = c.object<Sync>(0, Kind::Sync, false);
        std::uint32_t const flags = c.u(1); std::int64_t const timeout = c.wide(2);
        if (!valid(c, sync))
            return ok();
        if (flags != 0)
            c.error(GL_INVALID_VALUE, "the flags are not 0");
        else if (timeout < -1)
            c.error(GL_INVALID_VALUE, "not a timeout");
        return ok(););
    CALL("getSyncParameter", 2, Lost::Null,
        auto const sync = c.object<Sync>(0, Kind::Sync, false);
        std::uint32_t const name = c.u(1);
        if (!valid(c, sync))
            return js::Value::null();
        return to_js(c, c.gl.get_sync_parameter(*sync, name)););

    CALL("createTransformFeedback", 0, Lost::Null, return wrap(c.in, c.self, Kind::TransformFeedback, c.gl.create_transform_feedback()););
    CALL("deleteTransformFeedback", 1, Lost::Undefined,
        auto const object = c.object<TransformFeedback>(0, Kind::TransformFeedback, true);
        if (own(c, object.get()))
            c.gl.delete_transform_feedback(object);
        return ok(););
    CALL("isTransformFeedback", 1, Lost::False,
        auto const object = c.object<TransformFeedback>(0, Kind::TransformFeedback, true);
        return js::Value::boolean(is_live(c, object.get()) && object->bound_once););
    CALL("bindTransformFeedback", 2, Lost::Undefined,
        std::uint32_t const target = c.u(0);
        auto feedback = c.object<TransformFeedback>(1, Kind::TransformFeedback, true);
        if (!c.failed)
            c.gl.bind_transform_feedback(target, std::move(feedback));
        return ok(););
    CALL("beginTransformFeedback", 1, Lost::Undefined, c.gl.begin_transform_feedback(c.u(0)); return ok(););
    CALL("endTransformFeedback", 0, Lost::Undefined, c.gl.end_transform_feedback(); return ok(););
    CALL("pauseTransformFeedback", 0, Lost::Undefined, c.gl.pause_transform_feedback(); return ok(););
    CALL("resumeTransformFeedback", 0, Lost::Undefined, c.gl.resume_transform_feedback(); return ok(););
    CALL("transformFeedbackVaryings", 3, Lost::Undefined,
        auto const program = c.object<Program>(0, Kind::Program, false);
        auto names = strings_of(c, c.arg(1));
        std::uint32_t const mode = c.u(2);
        if (!names)
            return std::nullopt;
        if (valid(c, program))
            c.gl.transform_feedback_varyings(*program, std::move(*names), mode);
        return ok(););
    CALL("getTransformFeedbackVarying", 2, Lost::Null,
        auto const program = c.object<Program>(0, Kind::Program, false);
        std::uint32_t const index = c.u(1);
        if (!valid(c, program))
            return js::Value::null();
        if (!program->linked || index >= program->info.feedback.size()) {
            c.error(GL_INVALID_VALUE, "no such varying");
            return js::Value::null();
        }
        gpu::glsl::FeedbackVarying const& varying = program->info.feedback[index];
        return js::Value::object(
            c.interp.heap().allocate<ActiveInfoObject>(c.in.prototype("WebGLActiveInfo"), varying.name, varying.size, varying.type)););

    CALL("bindBufferBase", 3, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::uint32_t const index = c.u(1);
        auto buffer = c.object<Buffer>(2, Kind::Buffer, true);
        if (!c.failed)
            c.gl.bind_buffer_base(target, index, std::move(buffer));
        return ok(););
    CALL("bindBufferRange", 5, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::uint32_t const index = c.u(1);
        auto buffer = c.object<Buffer>(2, Kind::Buffer, true);
        std::int64_t const offset = c.wide(3); std::int64_t const size = c.wide(4);
        if (c.failed)
            return std::nullopt;
        if (buffer && size <= 0)
            c.error(GL_INVALID_VALUE, "the size is not positive");
        else
            c.gl.bind_buffer_range(target, index, std::move(buffer), offset, size);
        return ok(););
    CALL("getIndexedParameter", 2, Lost::Null,
        std::uint32_t const target = c.u(0); std::uint32_t const index = c.u(1);
        return to_js(c, c.gl.get_indexed_parameter(target, index)););
    CALL("getUniformIndices", 2, Lost::Null,
        auto const program = c.object<Program>(0, Kind::Program, false);
        auto const names = strings_of(c, c.arg(1));
        if (!names)
            return std::nullopt;
        if (!valid(c, program))
            return js::Value::null();
        gl::Param out;
        out.kind = gl::Param::Kind::Numbers;
        for (std::string const& name : *names) {
            double index = GL_INVALID_INDEX;
            for (std::size_t i = 0; program->linked && i < program->info.uniforms.size(); ++i) {
                std::string const& known = program->info.uniforms[i].name;
                if (known == name || known == name + "[0]") {
                    index = static_cast<double>(i);
                    break;
                }
            }
            out.numbers.push_back(index);
        }
        return to_js(c, out););
    CALL("getActiveUniforms", 3, Lost::Null,
        auto const program = c.object<Program>(0, Kind::Program, false);
        auto const indices = enums_of(c, c.arg(1));
        std::uint32_t const name = c.u(2);
        if (!indices)
            return std::nullopt;
        if (!valid(c, program))
            return js::Value::null();
        return to_js(c, c.gl.get_active_uniforms(*program, *indices, name)););
    CALL("getUniformBlockIndex", 2, Lost::Zero,
        auto const program = c.object<Program>(0, Kind::Program, false);
        std::string const name = c.text(1);
        if (!valid(c, program))
            return js::Value::number(GL_INVALID_INDEX);
        return js::Value::number(c.gl.get_uniform_block_index(*program, name)););
    CALL("getActiveUniformBlockParameter", 3, Lost::Null,
        auto const program = c.object<Program>(0, Kind::Program, false);
        std::uint32_t const index = c.u(1); std::uint32_t const name = c.u(2);
        if (!valid(c, program))
            return js::Value::null();
        return to_js(c, c.gl.get_active_uniform_block_parameter(*program, index, name)););
    CALL("getActiveUniformBlockName", 2, Lost::Null,
        auto const program = c.object<Program>(0, Kind::Program, false);
        std::uint32_t const index = c.u(1);
        if (!valid(c, program))
            return js::Value::null();
        std::optional<std::string> const name = c.gl.get_active_uniform_block_name(*program, index);
        return name ? c.in.string(*name) : js::Value::null(););
    CALL("uniformBlockBinding", 3, Lost::Undefined,
        auto const program = c.object<Program>(0, Kind::Program, false);
        std::uint32_t const index = c.u(1); std::uint32_t const binding = c.u(2);
        if (valid(c, program))
            c.gl.uniform_block_binding(*program, index, binding);
        return ok(););

    CALL("createVertexArray", 0, Lost::Null, return wrap(c.in, c.self, Kind::VertexArray, c.gl.create_vertex_array()););
    CALL("deleteVertexArray", 1, Lost::Undefined,
        auto const object = c.object<VertexArray>(0, Kind::VertexArray, true);
        if (own(c, object.get()))
            c.gl.delete_vertex_array(object);
        return ok(););
    CALL("isVertexArray", 1, Lost::False,
        auto const object = c.object<VertexArray>(0, Kind::VertexArray, true);
        return js::Value::boolean(is_live(c, object.get()) && object->bound_once););
    CALL("bindVertexArray", 1, Lost::Undefined,
        auto array = c.object<VertexArray>(0, Kind::VertexArray, true);
        if (!c.failed)
            c.gl.bind_vertex_array(std::move(array));
        return ok(););
#undef CALL
}

}
