#include "bindings/WebGL.h"

#include <algorithm>
#include <cmath>
#include <cstring>

// The methods of WebGLRenderingContext, which WebGL2RenderingContext has
// too (with more ways to call some of them): each reads its arguments as
// WebIDL converts them and hands them to the GL state, which checks them
// and keeps the error when one is wrong.

namespace sashfold::bindings::webgl {

using namespace gpu::gl;

bool pixel_view_matches(std::uint32_t type, View const& view, bool webgl2)
{
    if (!view.is_array)
        return false;
    switch (type) {
    case GL_UNSIGNED_BYTE:
        static_cast<void>(webgl2);
        return view.type == js::ElementType::Uint8 || view.type == js::ElementType::Uint8Clamped;
    case GL_BYTE:
        return view.type == js::ElementType::Int8;
    case GL_UNSIGNED_SHORT:
    case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1:
    case GL_HALF_FLOAT:
    case GL_HALF_FLOAT_OES:
        return view.type == js::ElementType::Uint16;
    case GL_SHORT:
        return view.type == js::ElementType::Int16;
    case GL_UNSIGNED_INT:
    case GL_UNSIGNED_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_10F_11F_11F_REV:
    case GL_UNSIGNED_INT_5_9_9_9_REV:
    case GL_UNSIGNED_INT_24_8:
        return view.type == js::ElementType::Uint32;
    case GL_INT:
        return view.type == js::ElementType::Int32;
    case GL_FLOAT:
        return view.type == js::ElementType::Float32;
    default:
        return false;
    }
}

namespace {

// sRGB colors as the same colors in Display P3: through linear light and the
// matrix between the two sets of primaries, which share a white point and a
// transfer curve (CSS Color 4 §10.2, §10.4).
std::vector<std::uint8_t> in_display_p3(PixelView pixels, bool premultiplied)
{
    static std::array<float, 256> const linear = [] {
        std::array<float, 256> table {};
        for (std::size_t i = 0; i < table.size(); ++i) {
            float const v = static_cast<float>(i) / 255.0f;
            table[i] = v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
        }
        return table;
    }();
    static std::vector<std::uint8_t> const encoded = [] {
        std::vector<std::uint8_t> table(16385);
        for (std::size_t i = 0; i < table.size(); ++i) {
            float const v = static_cast<float>(i) / 16384.0f;
            float const e = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
            table[i] = static_cast<std::uint8_t>(std::lround(std::clamp(e, 0.0f, 1.0f) * 255.0f));
        }
        return table;
    }();
    auto const encode = [](float v) { return encoded[static_cast<std::size_t>(std::clamp(v, 0.0f, 1.0f) * 16384.0f + 0.5f)]; };
    std::vector<std::uint8_t> out(pixels.size());
    for (std::size_t i = 0; i + 3 < pixels.size(); i += 4) {
        unsigned const a = pixels[i + 3];
        std::array<std::uint8_t, 3> color { pixels[i], pixels[i + 1], pixels[i + 2] };
        bool const divided = premultiplied && a != 0 && a != 255;
        if (divided) {
            for (std::uint8_t& one : color)
                one = static_cast<std::uint8_t>(std::min(255u, (one * 255u + a / 2) / a));
        }
        float const r = linear[color[0]];
        float const g = linear[color[1]];
        float const b = linear[color[2]];
        color = { encode(0.8224620f * r + 0.1775380f * g), encode(0.0331942f * r + 0.9668058f * g),
            encode(0.0170826f * r + 0.0723974f * g + 0.9105199f * b) };
        for (std::size_t j = 0; j < 3; ++j)
            out[i + j] = divided ? static_cast<std::uint8_t>((color[j] * a + 127u) / 255u) : color[j];
        out[i + 3] = pixels[i + 3];
    }
    return out;
}

}

bool source_picture_of(Call& c, js::Value const& source, TexturePicture& out)
{
    if (!texture_picture(c.in, source, out, c.name, c.self.version == 2 ? "WebGL2RenderingContext" : "WebGLRenderingContext")) {
        c.failed = true;
        return false;
    }
    if (!out.origin_clean) {
        c.failed = true;
        c.in.throw_dom_exception("SecurityError", "The picture is of another origin, and a texture may not be made of it.");
        return false;
    }
    if (!out.usable || out.width <= 0 || out.height <= 0 || out.pixels.empty()) {
        c.error(GL_INVALID_VALUE, "the source has no picture");
        return false;
    }
    if (c.self.unpack_display_p3 && !out.as_is) {
        auto const wide = std::make_shared<std::vector<std::uint8_t> const>(in_display_p3(out.pixels, out.premultiplied));
        out.pixels = PixelView(wide->data(), wide->size());
        out.kept = wide;
    }
    return true;
}

bool sub_view(Call& c, View& view, std::size_t offset_at, std::size_t length_at)
{
    std::uint32_t const offset = c.has(offset_at) ? c.u(offset_at) : 0;
    std::uint32_t const length = c.has(length_at) ? c.u(length_at) : 0;
    if (c.failed)
        return false;
    std::size_t const elements = view.size / view.element;
    if (offset > elements || (length != 0 && static_cast<std::size_t>(length) > elements - offset)) {
        c.error(GL_INVALID_VALUE, "the offset and length reach outside the array");
        return false;
    }
    view.data += static_cast<std::size_t>(offset) * view.element;
    view.size = (length != 0 ? static_cast<std::size_t>(length) : elements - offset) * view.element;
    return true;
}

namespace {

bool lower_equal(std::string_view a, std::string_view b)
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
        return (x >= 'A' && x <= 'Z' ? x - 'A' + 'a' : x) == (y >= 'A' && y <= 'Z' ? y - 'A' + 'a' : y);
    });
}

std::uint32_t float_bits(float value)
{
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, 4);
    return bits;
}

// Whether the context made the object: deleting one of another context's
// is an error, where deleting nothing is not.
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

template<Kind K>
Native create(Call& c, std::shared_ptr<gl::Object> made)
{
    return wrap(c.in, c.self, K, std::move(made));
}

bool is_live(Call& c, gl::Object const* object)
{
    return !c.failed && object && object->context == c.gl.id() && !object->deleted;
}

// A name handed to the GL state — an attribute's, a uniform's — is of the
// shading language's characters and no longer than WebGL allows; false
// with INVALID_VALUE set for any other.
bool name_ok(Call& c, std::string const& name)
{
    if (c.failed)
        return false;
    if (name.size() > (c.self.version == 2 ? 1024u : 256u)) {
        c.error(GL_INVALID_VALUE, "the name is too long");
        return false;
    }
    for (char const one : name) {
        auto const u = static_cast<unsigned char>(one);
        bool const printing = u >= 32 && u <= 126 && one != '"' && one != '$' && one != '`' && one != '@' && one != '\\' && one != '\'';
        if (!printing && !(u >= 9 && u <= 13)) {
            c.error(GL_INVALID_VALUE, "the name has a character the shading language does not");
            return false;
        }
    }
    return true;
}

// uniform[1234][fi] and uniform[1234]ui: the numbers themselves.
template<int K, int N>
Native uniform_numbers(Call& c)
{
    LocationObject* const location = c.location(0);
    std::uint32_t values[4] = {};
    for (int n = 0; n < N; ++n) {
        auto const at = static_cast<std::size_t>(n + 1);
        values[n] = K == 0 ? float_bits(c.f(at)) : K == 1 ? static_cast<std::uint32_t>(c.i(at)) : c.u(at);
    }
    if (c.failed || !location)
        return ok();
    c.gl.uniform(location->program.get(), location->serial, location->location, K, N, std::span<std::uint32_t const>(values, N));
    return ok();
}

// uniform[1234][fi]v: a list of them, of which WebGL 2 can name a part.
template<int K, int N>
Native uniform_list(Call& c)
{
    LocationObject* const location = c.location(0);
    std::vector<std::uint32_t> bits;
    if (K == 0) {
        std::optional<std::vector<float>> const values = floats_of(c, c.arg(1));
        if (!values)
            return std::nullopt;
        bits.resize(values->size());
        if (!bits.empty())
            std::memcpy(bits.data(), values->data(), bits.size() * 4);
    } else {
        std::optional<std::vector<std::int32_t>> const values = ints_of(c, c.arg(1), K == 2);
        if (!values)
            return std::nullopt;
        bits.resize(values->size());
        if (!bits.empty())
            std::memcpy(bits.data(), values->data(), bits.size() * 4);
    }
    std::size_t offset = 0;
    std::size_t length = bits.size();
    if (c.self.version == 2) {
        std::uint32_t const from = c.has(2) ? c.u(2) : 0;
        std::uint32_t const count = c.has(3) ? c.u(3) : 0;
        if (c.failed)
            return std::nullopt;
        if (from > bits.size() || (count != 0 && count > bits.size() - from)) {
            c.error(GL_INVALID_VALUE, "the offset and length reach outside the values");
            return ok();
        }
        offset = from;
        length = count != 0 ? count : bits.size() - from;
    }
    if (!location)
        return ok();
    c.gl.uniform(location->program.get(), location->serial, location->location, K, N, std::span<std::uint32_t const>(bits.data() + offset, length));
    return ok();
}

template<int C, int R>
Native uniform_matrix(Call& c)
{
    LocationObject* const location = c.location(0);
    bool const transpose = c.b(1);
    std::optional<std::vector<float>> const values = floats_of(c, c.arg(2));
    if (!values)
        return std::nullopt;
    std::size_t offset = 0;
    std::size_t length = values->size();
    if (c.self.version == 2) {
        std::uint32_t const from = c.has(3) ? c.u(3) : 0;
        std::uint32_t const count = c.has(4) ? c.u(4) : 0;
        if (c.failed)
            return std::nullopt;
        if (from > values->size() || (count != 0 && count > values->size() - from)) {
            c.error(GL_INVALID_VALUE, "the offset and length reach outside the values");
            return ok();
        }
        offset = from;
        length = count != 0 ? count : values->size() - from;
    }
    if (!location)
        return ok();
    c.gl.uniform_matrix(location->program.get(), location->serial, location->location, C, R, transpose,
        std::span<float const>(values->data() + offset, length));
    return ok();
}

template<int N>
Native vertex_attrib_numbers(Call& c)
{
    std::uint32_t const index = c.u(0);
    std::array<std::uint32_t, 4> bits { float_bits(0), float_bits(0), float_bits(0), float_bits(1) };
    for (int n = 0; n < N; ++n)
        bits[static_cast<std::size_t>(n)] = float_bits(c.f(static_cast<std::size_t>(n + 1)));
    if (c.failed)
        return std::nullopt;
    c.gl.vertex_attrib(index, 0, bits);
    return ok();
}

template<int N>
Native vertex_attrib_list(Call& c)
{
    std::uint32_t const index = c.u(0);
    std::optional<std::vector<float>> const values = floats_of(c, c.arg(1));
    if (!values)
        return std::nullopt;
    if (values->size() < static_cast<std::size_t>(N)) {
        c.error(GL_INVALID_VALUE, "too few values");
        return ok();
    }
    std::array<std::uint32_t, 4> bits { float_bits(0), float_bits(0), float_bits(0), float_bits(1) };
    for (int n = 0; n < N; ++n)
        bits[static_cast<std::size_t>(n)] = float_bits((*values)[static_cast<std::size_t>(n)]);
    c.gl.vertex_attrib(index, 0, bits);
    return ok();
}

// texImage2D and texSubImage2D, in every way they are called.
Native tex_image_2d(Call& c, bool sub)
{
    bool const two = c.self.version == 2;
    std::size_t const count = c.args.size();
    char const* const arities = two ? "Valid arities are: [6, 9, 10]" : "Valid arities are: [6, 9]";
    std::size_t const short_form = sub ? 7 : 6;
    if (count != short_form && count != 9 && !(two && count == 10))
        return c.type_error(sub ? (two ? "Valid arities are: [7, 9, 10]" : "Valid arities are: [7, 9]") : arities);
    std::uint32_t const target = c.u(0);
    std::int32_t const level = c.i(1);
    if (count == short_form) {
        // (target, level, internalformat, format, type, source), or with
        // offsets in place of the internal format.
        std::uint32_t const internal_format = sub ? 0 : c.u(2);
        std::int32_t const x = sub ? c.i(2) : 0;
        std::int32_t const y = sub ? c.i(3) : 0;
        std::uint32_t const format = c.u(sub ? 4 : 3);
        std::uint32_t const type = c.u(sub ? 5 : 4);
        if (c.failed)
            return std::nullopt;
        TexturePicture picture;
        if (!source_picture_of(c, c.arg(sub ? 6 : 5), picture))
            return c.failed ? Native(std::nullopt) : ok();
        Picture const pixels { picture.width, picture.height, picture.pixels.data(), picture.premultiplied, picture.as_is };
        if (sub)
            c.gl.tex_sub_image_2d(target, level, x, y, format, type, pixels);
        else
            c.gl.tex_image_2d(target, level, internal_format, format, type, pixels);
        return ok();
    }
    std::uint32_t const internal_format = sub ? 0 : c.u(2);
    std::int32_t const x = sub ? c.i(2) : 0;
    std::int32_t const y = sub ? c.i(3) : 0;
    std::int32_t const width = c.i(sub ? 4 : 3);
    std::int32_t const height = c.i(sub ? 5 : 4);
    std::int32_t const border = sub ? 0 : c.i(5);
    std::uint32_t const format = c.u(6);
    std::uint32_t const type = c.u(7);
    js::Value const pixels = c.arg(8);
    if (c.failed)
        return std::nullopt;
    if (two && pixels.is_number()) {
        // The pixels are in the buffer bound to PIXEL_UNPACK_BUFFER.
        std::int64_t const offset = c.wide(8);
        c.gl.tex_image_from_buffer(sub, false, target, level, internal_format, x, y, 0, width, height, 1, border, format, type, offset);
        return ok();
    }
    if (pixels.is_null() || pixels.is_undefined()) {
        if (c.gl.unpack_buffer_bound()) {
            c.error(GL_INVALID_OPERATION, "a buffer is bound to PIXEL_UNPACK_BUFFER");
            return ok();
        }
        if (sub)
            c.gl.tex_sub_image_2d(target, level, x, y, width, height, format, type, Bytes::none());
        else
            c.gl.tex_image_2d(target, level, internal_format, width, height, border, format, type, Bytes::none());
        return ok();
    }
    View view = view_of(pixels);
    if (!view.found || (!view.is_array && dynamic_cast<js::DataViewObject*>(pixels.as_object()) == nullptr)) {
        if (!two || count != 9)
            return c.type_error("parameter 9 is not of type 'ArrayBufferView'.");
        // WebGL 2: a picture, cut to the size the call names.
        TexturePicture picture;
        if (!source_picture_of(c, pixels, picture))
            return c.failed ? Native(std::nullopt) : ok();
        if (c.gl.unpack_buffer_bound()) {
            c.error(GL_INVALID_OPERATION, "a buffer is bound to PIXEL_UNPACK_BUFFER");
            return ok();
        }
        if (border != 0) {
            c.error(GL_INVALID_VALUE, "a border");
            return ok();
        }
        Picture const whole { picture.width, picture.height, picture.pixels.data(), picture.premultiplied, picture.as_is };
        gl::PictureCut const cut { width, height, 1 };
        if (sub)
            c.gl.tex_sub_image_2d(target, level, x, y, format, type, whole, &cut);
        else
            c.gl.tex_image_2d(target, level, internal_format, format, type, whole, &cut);
        return ok();
    }
    if (count == 10 && !sub_view(c, view, 9, 99))
        return c.failed ? Native(std::nullopt) : ok();
    if (!pixel_view_matches(type, view, two)) {
        // The format and type are judged first: a pair that is no pair at
        // all is that error, not this one.
        if (sub)
            c.gl.tex_sub_image_2d(target, level, x, y, 0, 0, format, type, Bytes::of(view.data, 0));
        else
            c.gl.tex_image_2d(target, level, internal_format, 0, 0, border, format, type, Bytes::none());
        if (!c.gl.has_messages())
            c.error(GL_INVALID_OPERATION, "the array is not of the type the pixels' type takes");
        return ok();
    }
    if (sub)
        c.gl.tex_sub_image_2d(target, level, x, y, width, height, format, type, Bytes::of(view.data, view.size));
    else
        c.gl.tex_image_2d(target, level, internal_format, width, height, border, format, type, Bytes::of(view.data, view.size));
    return ok();
}

Native read_pixels(Call& c)
{
    bool const two = c.self.version == 2;
    std::int32_t const x = c.i(0);
    std::int32_t const y = c.i(1);
    std::int32_t const width = c.i(2);
    std::int32_t const height = c.i(3);
    std::uint32_t const format = c.u(4);
    std::uint32_t const type = c.u(5);
    js::Value const pixels = c.arg(6);
    if (c.failed)
        return std::nullopt;
    if (two && pixels.is_number()) {
        c.gl.read_pixels_to_buffer(x, y, width, height, format, type, c.wide(6));
        return ok();
    }
    if (pixels.is_null() || pixels.is_undefined()) {
        if (two)
            return c.type_error("parameter 7 is not of type 'ArrayBufferView'.");
        c.error(GL_INVALID_VALUE, "no array to read into");
        return ok();
    }
    View view = view_of(pixels);
    if (!view.found || (!view.is_array && dynamic_cast<js::DataViewObject*>(pixels.as_object()) == nullptr))
        return c.type_error("parameter 7 is not of type 'ArrayBufferView'.");
    if (c.gl.pack_buffer_bound()) {
        c.error(GL_INVALID_OPERATION, "a buffer is bound to PIXEL_PACK_BUFFER");
        return ok();
    }
    if (two && c.args.size() > 7 && !sub_view(c, view, 7, 99))
        return c.failed ? Native(std::nullopt) : ok();
    bool matches = pixel_view_matches(type, view, two);
    // Bytes read as bytes into any array of bytes.
    if (!matches && type == GL_UNSIGNED_BYTE && view.is_array && view.type == js::ElementType::Uint8Clamped)
        matches = true;
    if (!matches) {
        // An enum that is none is said first.
        std::uint8_t nothing[1] = {};
        c.gl.read_pixels(x, y, 0, 0, format, type, nothing, 0);
        if (!c.gl.has_messages())
            c.error(GL_INVALID_OPERATION, "the array is not of the type the pixels' type takes");
        return ok();
    }
    c.gl.read_pixels(x, y, width, height, format, type, view.data, view.size);
    return ok();
}

Native buffer_data(Call& c)
{
    std::uint32_t const target = c.u(0);
    js::Value const data = c.arg(1);
    std::uint32_t const usage = c.u(2);
    if (c.failed)
        return std::nullopt;
    if (data.is_null() || data.is_undefined()) {
        // The GL state says a wrong target or usage first.
        c.gl.buffer_data(target, -1, nullptr, usage);
        return ok();
    }
    // An object that is no buffer of bytes is a size, as WebIDL picks the
    // overload: whatever number it converts to.
    if (data.is_object() && view_of(data).found) {
        View view = view_of(data);
        if (c.self.version == 2 && c.args.size() > 3) {
            if (!view.is_array && dynamic_cast<js::DataViewObject*>(data.as_object()) == nullptr)
                return c.type_error("parameter 2 is not of type 'ArrayBufferView'.");
            if (!sub_view(c, view, 3, 4))
                return c.failed ? Native(std::nullopt) : ok();
        }
        static std::uint8_t const nothing = 0;
        c.gl.buffer_data(target, static_cast<std::int64_t>(view.size), view.size ? view.data : &nothing, usage);
        return ok();
    }
    std::int64_t const size = c.wide(1);
    if (c.failed)
        return std::nullopt;
    c.gl.buffer_data(target, size, nullptr, usage);
    return ok();
}

Native buffer_sub_data(Call& c)
{
    std::uint32_t const target = c.u(0);
    std::int64_t const offset = c.wide(1);
    js::Value const data = c.arg(2);
    if (c.failed)
        return std::nullopt;
    View view = view_of(data);
    if (!view.found)
        return c.type_error("parameter 3 is not an ArrayBuffer or an ArrayBufferView.");
    if (c.self.version == 2 && c.args.size() > 3) {
        if (!view.is_array && dynamic_cast<js::DataViewObject*>(data.as_object()) == nullptr)
            return c.type_error("parameter 3 is not of type 'ArrayBufferView'.");
        if (!sub_view(c, view, 3, 4))
            return c.failed ? Native(std::nullopt) : ok();
    }
    static std::uint8_t const nothing = 0;
    c.gl.buffer_sub_data(target, offset, view.size ? view.data : &nothing, view.size);
    return ok();
}

Native compressed_tex_image_2d(Call& c, bool sub)
{
    bool const two = c.self.version == 2;
    std::uint32_t const target = c.u(0);
    std::int32_t const level = c.i(1);
    std::uint32_t const internal_format = sub ? 0 : c.u(2);
    std::int32_t const x = sub ? c.i(2) : 0;
    std::int32_t const y = sub ? c.i(3) : 0;
    std::int32_t const width = c.i(sub ? 4 : 3);
    std::int32_t const height = c.i(sub ? 5 : 4);
    std::int32_t const border = sub ? 0 : c.i(5);
    std::uint32_t const format = sub ? c.u(6) : 0;
    std::size_t const data_at = sub ? 7 : 6;
    js::Value const data = c.arg(data_at);
    if (c.failed)
        return std::nullopt;
    if (two && data.is_number()) {
        // (…, imageSize, offset): the blocks are in the unpack buffer.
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
        Bytes const bytes = Bytes::of(buffer->data.data() + offset, static_cast<std::size_t>(size));
        if (sub)
            c.gl.compressed_tex_sub_image(false, target, level, x, y, 0, width, height, 1, format, bytes);
        else
            c.gl.compressed_tex_image(false, target, level, internal_format, width, height, 1, border, bytes);
        return ok();
    }
    View view = view_of(data);
    if (!view.found || (!view.is_array && dynamic_cast<js::DataViewObject*>(data.as_object()) == nullptr))
        return c.type_error("the data is not of type 'ArrayBufferView'.");
    if (two && c.args.size() > data_at + 1 && !sub_view(c, view, data_at + 1, data_at + 2))
        return c.failed ? Native(std::nullopt) : ok();
    if (two && c.gl.unpack_buffer_bound()) {
        c.error(GL_INVALID_OPERATION, "a buffer is bound to PIXEL_UNPACK_BUFFER");
        return ok();
    }
    static std::uint8_t const nothing = 0;
    Bytes const bytes = Bytes::of(view.size ? view.data : &nothing, view.size);
    if (sub)
        c.gl.compressed_tex_sub_image(false, target, level, x, y, 0, width, height, 1, format, bytes);
    else
        c.gl.compressed_tex_image(false, target, level, internal_format, width, height, 1, border, bytes);
    return ok();
}

Native active_info(Call& c, bool attribute)
{
    std::shared_ptr<Program> const program = c.object<Program>(0, Kind::Program, false);
    std::uint32_t const index = c.u(1);
    if (!valid(c, program))
        return c.failed ? Native(std::nullopt) : js::Value::null();
    if (!program->linked) {
        c.error(GL_INVALID_VALUE, "the program has not linked");
        return js::Value::null();
    }
    std::string name;
    int size = 1;
    std::uint32_t type = 0;
    if (attribute) {
        if (index >= program->info.attributes.size()) {
            c.error(GL_INVALID_VALUE, "no such attribute");
            return js::Value::null();
        }
        name = program->info.attributes[index].name;
        size = program->info.attributes[index].size;
        type = program->info.attributes[index].type;
    } else if (index >= program->info.uniforms.size()) {
        // A program that reads gl_DepthRange has its three members after
        // its own uniforms, as GL counts built-in uniforms among the active.
        static constexpr char const* depth_range[3] = { "gl_DepthRange.near", "gl_DepthRange.far", "gl_DepthRange.diff" };
        std::size_t const past = index - program->info.uniforms.size();
        if (!program->info.reads_builtins || past >= 3) {
            c.error(GL_INVALID_VALUE, "no such uniform");
            return js::Value::null();
        }
        name = depth_range[past];
        type = GL_FLOAT;
    } else {
        name = program->info.uniforms[index].name;
        size = program->info.uniforms[index].size;
        type = program->info.uniforms[index].type;
    }
    return js::Value::object(c.interp.heap().allocate<ActiveInfoObject>(c.in.prototype("WebGLActiveInfo"), std::move(name), size, type));
}

}

void install_webgl1_calls(Realm::Internals& in, js::Object& p, bool webgl2)
{
#define CALL(name, length, lost, ...) method(in, p, name, length, [](Call& c) -> Native { __VA_ARGS__ }, lost)
    CALL("activeTexture", 1, Lost::Undefined, c.gl.active_texture(c.u(0)); return ok(););
    CALL("attachShader", 2, Lost::Undefined,
        auto const program = c.object<Program>(0, Kind::Program, false);
        auto const shader = c.object<Shader>(1, Kind::Shader, false);
        if (valid(c, program) && valid(c, shader))
            c.gl.attach_shader(*program, shader);
        return ok(););
    CALL("bindAttribLocation", 3, Lost::Undefined,
        auto const program = c.object<Program>(0, Kind::Program, false);
        std::uint32_t const index = c.u(1);
        std::string const name = c.text(2);
        if (valid(c, program) && name_ok(c, name))
            c.gl.bind_attrib_location(*program, index, name);
        return ok(););
    CALL("bindBuffer", 2, Lost::Undefined,
        std::uint32_t const target = c.u(0);
        auto buffer = c.object<Buffer>(1, Kind::Buffer, true);
        if (!c.failed)
            c.gl.bind_buffer(target, std::move(buffer));
        return ok(););
    CALL("bindFramebuffer", 2, Lost::Undefined,
        std::uint32_t const target = c.u(0);
        auto framebuffer = c.object<Framebuffer>(1, Kind::Framebuffer, true);
        if (!c.failed)
            c.gl.bind_framebuffer(target, std::move(framebuffer));
        return ok(););
    CALL("bindRenderbuffer", 2, Lost::Undefined,
        std::uint32_t const target = c.u(0);
        auto renderbuffer = c.object<Renderbuffer>(1, Kind::Renderbuffer, true);
        if (!c.failed)
            c.gl.bind_renderbuffer(target, std::move(renderbuffer));
        return ok(););
    CALL("bindTexture", 2, Lost::Undefined,
        std::uint32_t const target = c.u(0);
        auto texture = c.object<Texture>(1, Kind::Texture, true);
        if (!c.failed)
            c.gl.bind_texture(target, std::move(texture));
        return ok(););
    CALL("blendColor", 4, Lost::Undefined,
        float const r = c.f(0); float const g = c.f(1); float const b = c.f(2); float const a = c.f(3);
        c.gl.blend_color(r, g, b, a);
        return ok(););
    CALL("blendEquation", 1, Lost::Undefined, std::uint32_t const mode = c.u(0); c.gl.blend_equation_separate(mode, mode); return ok(););
    CALL("blendEquationSeparate", 2, Lost::Undefined,
        std::uint32_t const rgb = c.u(0); std::uint32_t const alpha = c.u(1);
        c.gl.blend_equation_separate(rgb, alpha);
        return ok(););
    CALL("blendFunc", 2, Lost::Undefined,
        std::uint32_t const source = c.u(0); std::uint32_t const dest = c.u(1);
        c.gl.blend_func_separate(source, dest, source, dest);
        return ok(););
    CALL("blendFuncSeparate", 4, Lost::Undefined,
        std::uint32_t const a = c.u(0); std::uint32_t const b = c.u(1); std::uint32_t const d = c.u(2); std::uint32_t const e = c.u(3);
        c.gl.blend_func_separate(a, b, d, e);
        return ok(););
    method(in, p, "bufferData", 3, buffer_data);
    method(in, p, "bufferSubData", 3, buffer_sub_data);
    CALL("checkFramebufferStatus", 1, Lost::Unsupported, return js::Value::number(c.gl.check_framebuffer_status(c.u(0))););
    CALL("clear", 1, Lost::Undefined, c.gl.clear(c.u(0)); return ok(););
    CALL("clearColor", 4, Lost::Undefined,
        float const r = c.f(0); float const g = c.f(1); float const b = c.f(2); float const a = c.f(3);
        c.gl.clear_color(r, g, b, a);
        return ok(););
    CALL("clearDepth", 1, Lost::Undefined, c.gl.clear_depth(c.f(0)); return ok(););
    CALL("clearStencil", 1, Lost::Undefined, c.gl.clear_stencil(c.i(0)); return ok(););
    CALL("colorMask", 4, Lost::Undefined, c.gl.color_mask(c.b(0), c.b(1), c.b(2), c.b(3)); return ok(););
    CALL("compileShader", 1, Lost::Undefined,
        auto const shader = c.object<Shader>(0, Kind::Shader, false);
        if (valid(c, shader))
            c.gl.compile_shader(*shader);
        return ok(););
    method(in, p, "compressedTexImage2D", 7, [](Call& c) -> Native { return compressed_tex_image_2d(c, false); });
    method(in, p, "compressedTexSubImage2D", 8, [](Call& c) -> Native { return compressed_tex_image_2d(c, true); });
    CALL("copyTexImage2D", 8, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::int32_t const level = c.i(1); std::uint32_t const format = c.u(2);
        std::int32_t const x = c.i(3); std::int32_t const y = c.i(4); std::int32_t const w = c.i(5); std::int32_t const h = c.i(6);
        std::int32_t const border = c.i(7);
        c.gl.copy_tex_image_2d(target, level, format, x, y, w, h, border);
        return ok(););
    CALL("copyTexSubImage2D", 8, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::int32_t const level = c.i(1); std::int32_t const xo = c.i(2); std::int32_t const yo = c.i(3);
        std::int32_t const x = c.i(4); std::int32_t const y = c.i(5); std::int32_t const w = c.i(6); std::int32_t const h = c.i(7);
        c.gl.copy_tex_sub_image_2d(target, level, xo, yo, x, y, w, h);
        return ok(););
    CALL("createBuffer", 0, Lost::Null, return create<Kind::Buffer>(c, c.gl.create_buffer()););
    CALL("createFramebuffer", 0, Lost::Null, return create<Kind::Framebuffer>(c, c.gl.create_framebuffer()););
    CALL("createProgram", 0, Lost::Null, return create<Kind::Program>(c, c.gl.create_program()););
    CALL("createRenderbuffer", 0, Lost::Null, return create<Kind::Renderbuffer>(c, c.gl.create_renderbuffer()););
    CALL("createShader", 1, Lost::Null, return create<Kind::Shader>(c, c.gl.create_shader(c.u(0))););
    CALL("createTexture", 0, Lost::Null, return create<Kind::Texture>(c, c.gl.create_texture()););
    CALL("cullFace", 1, Lost::Undefined, c.gl.cull_face(c.u(0)); return ok(););
    CALL("deleteBuffer", 1, Lost::Undefined,
        auto const object = c.object<Buffer>(0, Kind::Buffer, true);
        if (own(c, object.get()))
            c.gl.delete_buffer(object);
        return ok(););
    CALL("deleteFramebuffer", 1, Lost::Undefined,
        auto const object = c.object<Framebuffer>(0, Kind::Framebuffer, true);
        if (own(c, object.get()))
            c.gl.delete_framebuffer(object);
        return ok(););
    CALL("deleteProgram", 1, Lost::Undefined,
        auto const object = c.object<Program>(0, Kind::Program, true);
        if (own(c, object.get()))
            c.gl.delete_program(object);
        return ok(););
    CALL("deleteRenderbuffer", 1, Lost::Undefined,
        auto const object = c.object<Renderbuffer>(0, Kind::Renderbuffer, true);
        if (own(c, object.get()))
            c.gl.delete_renderbuffer(object);
        return ok(););
    CALL("deleteShader", 1, Lost::Undefined,
        auto const object = c.object<Shader>(0, Kind::Shader, true);
        if (own(c, object.get()))
            c.gl.delete_shader(object);
        return ok(););
    CALL("deleteTexture", 1, Lost::Undefined,
        auto const object = c.object<Texture>(0, Kind::Texture, true);
        if (own(c, object.get()))
            c.gl.delete_texture(object);
        return ok(););
    CALL("depthFunc", 1, Lost::Undefined, c.gl.depth_func(c.u(0)); return ok(););
    CALL("depthMask", 1, Lost::Undefined, c.gl.depth_mask(c.b(0)); return ok(););
    CALL("depthRange", 2, Lost::Undefined, float const n = c.f(0); float const f = c.f(1); c.gl.depth_range(n, f); return ok(););
    CALL("detachShader", 2, Lost::Undefined,
        auto const program = c.object<Program>(0, Kind::Program, false);
        auto const shader = c.object<Shader>(1, Kind::Shader, false);
        if (valid(c, program) && valid(c, shader))
            c.gl.detach_shader(*program, *shader);
        return ok(););
    CALL("disable", 1, Lost::Undefined, c.gl.set_capability(c.u(0), false); return ok(););
    CALL("disableVertexAttribArray", 1, Lost::Undefined, c.gl.enable_vertex_attrib_array(c.u(0), false); return ok(););
    CALL("drawArrays", 3, Lost::Undefined,
        std::uint32_t const mode = c.u(0); std::int32_t const first = c.i(1); std::int32_t const count = c.i(2);
        c.gl.draw_arrays(mode, first, count, 1, false);
        return ok(););
    CALL("drawElements", 4, Lost::Undefined,
        std::uint32_t const mode = c.u(0); std::int32_t const count = c.i(1); std::uint32_t const type = c.u(2); std::int64_t const offset = c.wide(3);
        c.gl.draw_elements(mode, count, type, offset, 1, false);
        return ok(););
    CALL("enable", 1, Lost::Undefined, c.gl.set_capability(c.u(0), true); return ok(););
    CALL("enableVertexAttribArray", 1, Lost::Undefined, c.gl.enable_vertex_attrib_array(c.u(0), true); return ok(););
    CALL("finish", 0, Lost::Undefined, c.gl.finish(); return ok(););
    CALL("flush", 0, Lost::Undefined, c.gl.flush(); return ok(););
    CALL("framebufferRenderbuffer", 4, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::uint32_t const attachment = c.u(1); std::uint32_t const kind = c.u(2);
        auto renderbuffer = c.object<Renderbuffer>(3, Kind::Renderbuffer, true);
        if (!c.failed)
            c.gl.framebuffer_renderbuffer(target, attachment, kind, std::move(renderbuffer));
        return ok(););
    CALL("framebufferTexture2D", 5, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::uint32_t const attachment = c.u(1); std::uint32_t const kind = c.u(2);
        auto texture = c.object<Texture>(3, Kind::Texture, true);
        std::int32_t const level = c.i(4);
        if (!c.failed)
            c.gl.framebuffer_texture_2d(target, attachment, kind, std::move(texture), level);
        return ok(););
    CALL("frontFace", 1, Lost::Undefined, c.gl.front_face(c.u(0)); return ok(););
    CALL("generateMipmap", 1, Lost::Undefined, c.gl.generate_mipmap(c.u(0)); return ok(););
    method(in, p, "getActiveAttrib", 2, [](Call& c) -> Native { return active_info(c, true); }, Lost::Null);
    method(in, p, "getActiveUniform", 2, [](Call& c) -> Native { return active_info(c, false); }, Lost::Null);
    CALL("getAttachedShaders", 1, Lost::Null,
        auto const program = c.object<Program>(0, Kind::Program, false);
        if (!valid(c, program))
            return c.failed ? Native(std::nullopt) : js::Value::null();
        js::Interpreter::Roots const roots(c.interp);
        std::vector<js::Value> shaders;
        for (std::shared_ptr<Shader> const& shader : { program->vertex, program->fragment }) {
            if (shader)
                shaders.push_back(c.interp.root(wrap(c.in, c.self, Kind::Shader, shader)));
        }
        return js::Value::object(c.interp.new_array(shaders)););
    CALL("getAttribLocation", 2, Lost::MinusOne,
        auto const program = c.object<Program>(0, Kind::Program, false);
        std::string const name = c.text(1);
        if (!valid(c, program) || !name_ok(c, name))
            return js::Value::number(-1);
        return js::Value::number(c.gl.get_attrib_location(*program, name)););
    CALL("getBufferParameter", 2, Lost::Null,
        std::uint32_t const target = c.u(0); std::uint32_t const name = c.u(1);
        return to_js(c, c.gl.get_buffer_parameter(target, name)););
    CALL("getParameter", 1, Lost::Null, return to_js(c, c.gl.get_parameter(c.u(0))););
    CALL("getExtension", 1, Lost::Null,
        std::string const name = c.text(0);
        if (c.failed)
            return std::nullopt;
        for (std::size_t i = 0; i < static_cast<std::size_t>(Extension::Count); ++i) {
            auto const extension = static_cast<Extension>(i);
            if (lower_equal(name, extension_name(extension)) && c.gl.supports(extension))
                return extension_object(c, extension);
        }
        return js::Value::null(););
    CALL("getSupportedExtensions", 0, Lost::Null,
        js::Interpreter::Roots const roots(c.interp);
        std::vector<js::Value> names;
        for (std::size_t i = 0; i < static_cast<std::size_t>(Extension::Count); ++i) {
            auto const extension = static_cast<Extension>(i);
            if (c.gl.supports(extension))
                names.push_back(c.interp.root(c.in.string(extension_name(extension))));
        }
        return js::Value::object(c.interp.new_array(names)););
    CALL("getFramebufferAttachmentParameter", 3, Lost::Null,
        std::uint32_t const target = c.u(0); std::uint32_t const attachment = c.u(1); std::uint32_t const name = c.u(2);
        return to_js(c, c.gl.get_framebuffer_attachment_parameter(target, attachment, name)););
    CALL("getProgramParameter", 2, Lost::Null,
        auto const program = c.object<Program>(0, Kind::Program, false);
        std::uint32_t const name = c.u(1);
        if (!valid(c, program))
            return js::Value::null();
        return to_js(c, c.gl.get_program_parameter(*program, name)););
    CALL("getProgramInfoLog", 1, Lost::Null,
        auto const program = c.object<Program>(0, Kind::Program, false);
        if (!valid(c, program))
            return js::Value::null();
        return c.in.string(program->log););
    CALL("getRenderbufferParameter", 2, Lost::Null,
        std::uint32_t const target = c.u(0); std::uint32_t const name = c.u(1);
        return to_js(c, c.gl.get_renderbuffer_parameter(target, name)););
    CALL("getShaderParameter", 2, Lost::Null,
        auto const shader = c.object<Shader>(0, Kind::Shader, false);
        std::uint32_t const name = c.u(1);
        if (!valid(c, shader))
            return js::Value::null();
        return to_js(c, c.gl.get_shader_parameter(*shader, name)););
    CALL("getShaderPrecisionFormat", 2, Lost::Null,
        std::uint32_t const shader = c.u(0); std::uint32_t const precision = c.u(1);
        int format[3] = {};
        if (c.failed || !c.gl.shader_precision_format(shader, precision, format))
            return js::Value::null();
        return js::Value::object(c.interp.heap().allocate<PrecisionObject>(c.in.prototype("WebGLShaderPrecisionFormat"), format[0], format[1], format[2])););
    CALL("getShaderInfoLog", 1, Lost::Null,
        auto const shader = c.object<Shader>(0, Kind::Shader, false);
        if (!valid(c, shader))
            return js::Value::null();
        return c.in.string(shader->log););
    CALL("getShaderSource", 1, Lost::Null,
        auto const shader = c.object<Shader>(0, Kind::Shader, false);
        if (!valid(c, shader))
            return js::Value::null();
        return c.in.string(shader->source););
    CALL("getTexParameter", 2, Lost::Null,
        std::uint32_t const target = c.u(0); std::uint32_t const name = c.u(1);
        return to_js(c, c.gl.get_tex_parameter(target, name)););
    CALL("getUniform", 2, Lost::Null,
        auto const program = c.object<Program>(0, Kind::Program, false);
        LocationObject* const location = c.location(1);
        if (c.failed)
            return std::nullopt;
        if (!location)
            return c.type_error("parameter 2 is not of type 'WebGLUniformLocation'.");
        if (!valid(c, program))
            return js::Value::null();
        if (location->program != program) {
            c.error(GL_INVALID_OPERATION, "the location is not of this program");
            return js::Value::null();
        }
        return to_js(c, c.gl.get_uniform(*program, location->serial, location->location)););
    CALL("getUniformLocation", 2, Lost::Null,
        auto const program = c.object<Program>(0, Kind::Program, false);
        std::string const name = c.text(1);
        if (!valid(c, program) || !name_ok(c, name))
            return js::Value::null();
        int const location = c.gl.get_uniform_location(*program, name);
        if (location < 0)
            return js::Value::null();
        return js::Value::object(
            c.interp.heap().allocate<LocationObject>(c.in.prototype("WebGLUniformLocation"), program, program->link_serial, location)););
    CALL("getVertexAttrib", 2, Lost::Null,
        std::uint32_t const index = c.u(0); std::uint32_t const name = c.u(1);
        return to_js(c, c.gl.get_vertex_attrib(index, name)););
    CALL("getVertexAttribOffset", 2, Lost::Zero,
        std::uint32_t const index = c.u(0); std::uint32_t const name = c.u(1);
        return js::Value::number(static_cast<double>(c.gl.get_vertex_attrib_offset(index, name))););
    CALL("hint", 2, Lost::Undefined, std::uint32_t const target = c.u(0); std::uint32_t const mode = c.u(1); c.gl.hint(target, mode); return ok(););
    CALL("isBuffer", 1, Lost::False,
        auto const object = c.object<Buffer>(0, Kind::Buffer, true);
        return js::Value::boolean(is_live(c, object.get()) && object->bound_once););
    CALL("isEnabled", 1, Lost::False, return js::Value::boolean(c.gl.is_enabled(c.u(0))););
    CALL("isFramebuffer", 1, Lost::False,
        auto const object = c.object<Framebuffer>(0, Kind::Framebuffer, true);
        return js::Value::boolean(is_live(c, object.get()) && object->bound_once););
    // A deleted program still in use, and a deleted shader still attached,
    // are objects until they are let go.
    CALL("isProgram", 1, Lost::False,
        auto const object = c.object<Program>(0, Kind::Program, true);
        return js::Value::boolean(is_live(c, object.get())
            || (!c.failed && object && object->context == c.gl.id() && c.gl.current_program() == object)););
    CALL("isRenderbuffer", 1, Lost::False,
        auto const object = c.object<Renderbuffer>(0, Kind::Renderbuffer, true);
        return js::Value::boolean(is_live(c, object.get()) && object->bound_once););
    CALL("isShader", 1, Lost::False,
        auto const object = c.object<Shader>(0, Kind::Shader, true);
        return js::Value::boolean(is_live(c, object.get()) || (!c.failed && object && object->context == c.gl.id() && object->attachments > 0)););
    CALL("isTexture", 1, Lost::False,
        auto const object = c.object<Texture>(0, Kind::Texture, true);
        return js::Value::boolean(is_live(c, object.get()) && object->target != 0););
    CALL("lineWidth", 1, Lost::Undefined, c.gl.line_width(c.f(0)); return ok(););
    CALL("linkProgram", 1, Lost::Undefined,
        auto const program = c.object<Program>(0, Kind::Program, false);
        if (valid(c, program))
            c.gl.link_program(*program);
        return ok(););
    CALL("pixelStorei", 2, Lost::Undefined,
        std::uint32_t const name = c.u(0);
        // The flags are booleans, which a page may hand in as such.
        js::Value const value = c.arg(1);
        std::int32_t const number = value.is_boolean() ? (value.as_boolean() ? 1 : 0) : c.i(1);
        c.gl.pixel_store(name, number);
        return ok(););
    CALL("polygonOffset", 2, Lost::Undefined, float const factor = c.f(0); float const units = c.f(1); c.gl.polygon_offset(factor, units); return ok(););
    method(in, p, "readPixels", 7, read_pixels);
    CALL("renderbufferStorage", 4, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::uint32_t const format = c.u(1); std::int32_t const w = c.i(2); std::int32_t const h = c.i(3);
        c.gl.renderbuffer_storage(target, 0, format, w, h, false);
        return ok(););
    CALL("sampleCoverage", 2, Lost::Undefined, float const value = c.f(0); c.gl.sample_coverage(value, c.b(1)); return ok(););
    CALL("scissor", 4, Lost::Undefined,
        std::int32_t const x = c.i(0); std::int32_t const y = c.i(1); std::int32_t const w = c.i(2); std::int32_t const h = c.i(3);
        c.gl.scissor(x, y, w, h);
        return ok(););
    CALL("shaderSource", 2, Lost::Undefined,
        auto const shader = c.object<Shader>(0, Kind::Shader, false);
        std::string source = c.text(1);
        if (valid(c, shader))
            c.gl.shader_source(*shader, std::move(source));
        return ok(););
    CALL("stencilFunc", 3, Lost::Undefined,
        std::uint32_t const func = c.u(0); std::int32_t const reference = c.i(1); std::uint32_t const mask = c.u(2);
        c.gl.stencil_func_separate(GL_FRONT_AND_BACK, func, reference, mask);
        return ok(););
    CALL("stencilFuncSeparate", 4, Lost::Undefined,
        std::uint32_t const face = c.u(0); std::uint32_t const func = c.u(1); std::int32_t const reference = c.i(2); std::uint32_t const mask = c.u(3);
        c.gl.stencil_func_separate(face, func, reference, mask);
        return ok(););
    CALL("stencilMask", 1, Lost::Undefined, c.gl.stencil_mask_separate(GL_FRONT_AND_BACK, c.u(0)); return ok(););
    CALL("stencilMaskSeparate", 2, Lost::Undefined,
        std::uint32_t const face = c.u(0); std::uint32_t const mask = c.u(1);
        c.gl.stencil_mask_separate(face, mask);
        return ok(););
    CALL("stencilOp", 3, Lost::Undefined,
        std::uint32_t const fail = c.u(0); std::uint32_t const depth_fail = c.u(1); std::uint32_t const pass = c.u(2);
        c.gl.stencil_op_separate(GL_FRONT_AND_BACK, fail, depth_fail, pass);
        return ok(););
    CALL("stencilOpSeparate", 4, Lost::Undefined,
        std::uint32_t const face = c.u(0); std::uint32_t const fail = c.u(1); std::uint32_t const depth_fail = c.u(2); std::uint32_t const pass = c.u(3);
        c.gl.stencil_op_separate(face, fail, depth_fail, pass);
        return ok(););
    method(in, p, "texImage2D", 6, [](Call& c) -> Native { return tex_image_2d(c, false); });
    method(in, p, "texSubImage2D", 7, [](Call& c) -> Native { return tex_image_2d(c, true); });
    CALL("texParameterf", 3, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::uint32_t const name = c.u(1); double const value = c.number(2);
        c.gl.tex_parameter(target, name, static_cast<double>(static_cast<float>(value)), true);
        return ok(););
    CALL("texParameteri", 3, Lost::Undefined,
        std::uint32_t const target = c.u(0); std::uint32_t const name = c.u(1); std::int32_t const value = c.i(2);
        c.gl.tex_parameter(target, name, value, false);
        return ok(););
    method(in, p, "uniform1f", 2, uniform_numbers<0, 1>);
    method(in, p, "uniform2f", 3, uniform_numbers<0, 2>);
    method(in, p, "uniform3f", 4, uniform_numbers<0, 3>);
    method(in, p, "uniform4f", 5, uniform_numbers<0, 4>);
    method(in, p, "uniform1i", 2, uniform_numbers<1, 1>);
    method(in, p, "uniform2i", 3, uniform_numbers<1, 2>);
    method(in, p, "uniform3i", 4, uniform_numbers<1, 3>);
    method(in, p, "uniform4i", 5, uniform_numbers<1, 4>);
    method(in, p, "uniform1fv", 2, uniform_list<0, 1>);
    method(in, p, "uniform2fv", 2, uniform_list<0, 2>);
    method(in, p, "uniform3fv", 2, uniform_list<0, 3>);
    method(in, p, "uniform4fv", 2, uniform_list<0, 4>);
    method(in, p, "uniform1iv", 2, uniform_list<1, 1>);
    method(in, p, "uniform2iv", 2, uniform_list<1, 2>);
    method(in, p, "uniform3iv", 2, uniform_list<1, 3>);
    method(in, p, "uniform4iv", 2, uniform_list<1, 4>);
    method(in, p, "uniformMatrix2fv", 3, uniform_matrix<2, 2>);
    method(in, p, "uniformMatrix3fv", 3, uniform_matrix<3, 3>);
    method(in, p, "uniformMatrix4fv", 3, uniform_matrix<4, 4>);
    if (webgl2) {
        method(in, p, "uniform1ui", 2, uniform_numbers<2, 1>);
        method(in, p, "uniform2ui", 3, uniform_numbers<2, 2>);
        method(in, p, "uniform3ui", 4, uniform_numbers<2, 3>);
        method(in, p, "uniform4ui", 5, uniform_numbers<2, 4>);
        method(in, p, "uniform1uiv", 2, uniform_list<2, 1>);
        method(in, p, "uniform2uiv", 2, uniform_list<2, 2>);
        method(in, p, "uniform3uiv", 2, uniform_list<2, 3>);
        method(in, p, "uniform4uiv", 2, uniform_list<2, 4>);
        method(in, p, "uniformMatrix2x3fv", 3, uniform_matrix<2, 3>);
        method(in, p, "uniformMatrix2x4fv", 3, uniform_matrix<2, 4>);
        method(in, p, "uniformMatrix3x2fv", 3, uniform_matrix<3, 2>);
        method(in, p, "uniformMatrix3x4fv", 3, uniform_matrix<3, 4>);
        method(in, p, "uniformMatrix4x2fv", 3, uniform_matrix<4, 2>);
        method(in, p, "uniformMatrix4x3fv", 3, uniform_matrix<4, 3>);
    }
    CALL("useProgram", 1, Lost::Undefined,
        auto program = c.object<Program>(0, Kind::Program, true);
        if (!c.failed)
            c.gl.use_program(std::move(program));
        return ok(););
    CALL("validateProgram", 1, Lost::Undefined,
        auto const program = c.object<Program>(0, Kind::Program, false);
        if (valid(c, program))
            c.gl.validate_program(*program);
        return ok(););
    method(in, p, "vertexAttrib1f", 2, vertex_attrib_numbers<1>);
    method(in, p, "vertexAttrib2f", 3, vertex_attrib_numbers<2>);
    method(in, p, "vertexAttrib3f", 4, vertex_attrib_numbers<3>);
    method(in, p, "vertexAttrib4f", 5, vertex_attrib_numbers<4>);
    method(in, p, "vertexAttrib1fv", 2, vertex_attrib_list<1>);
    method(in, p, "vertexAttrib2fv", 2, vertex_attrib_list<2>);
    method(in, p, "vertexAttrib3fv", 2, vertex_attrib_list<3>);
    method(in, p, "vertexAttrib4fv", 2, vertex_attrib_list<4>);
    CALL("vertexAttribPointer", 6, Lost::Undefined,
        std::uint32_t const index = c.u(0); std::int32_t const size = c.i(1); std::uint32_t const type = c.u(2); bool const normalized = c.b(3);
        std::int32_t const stride = c.i(4); std::int64_t const offset = c.wide(5);
        c.gl.vertex_attrib_pointer(index, size, type, normalized, stride, offset, false);
        return ok(););
    CALL("viewport", 4, Lost::Undefined,
        std::int32_t const x = c.i(0); std::int32_t const y = c.i(1); std::int32_t const w = c.i(2); std::int32_t const h = c.i(3);
        c.gl.viewport(x, y, w, h);
        return ok(););
#undef CALL
}

}
