#include "bindings/WebGL.h"

#include <algorithm>

// The extension objects getExtension hands out: one for each extension of
// each context, made when it is first asked for (which is also what turns
// the extension on in the GL state), with the constants and methods the
// extension's specification gives it.

namespace sashfold::bindings::webgl {

using namespace gpu::gl;

namespace {

void ext_method(Realm::Internals& in, js::Object& object, char const* name, int length, Body body, Lost lost = Lost::Undefined)
{
    define_operation(in.interpreter, object, name, length,
        js::NativeFunction::Callback([body, lost, name](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            auto* const extension = object_as<ExtensionObject>(this_value);
            if (!extension)
                return interp.throw_type_error("Illegal invocation");
            ContextObject& self = *extension->context;
            Realm::Internals& internals = internals_of(interp);
            if (self.is_lost()) {
                // A lost context still makes objects, which belong to none.
                if (lost == Lost::Null && std::string_view(name) == "createVertexArrayOES")
                    return wrap(internals, self, Kind::VertexArray, std::make_shared<gl::VertexArray>());
                if (lost == Lost::Null)
                    return js::Value::null();
                if (lost == Lost::False)
                    return js::Value::boolean(false);
                return js::Value::undefined();
            }
            Call call { internals, interp, self, *self.context, args, name };
            Native const result = body(call);
            after_call(internals, self);
            if (call.failed)
                return std::nullopt;
            return result;
        }));
}

void constant(Realm::Internals& in, js::Object& object, char const* name, std::uint32_t value)
{
    js::define_value(in.interpreter, object, name, js::Value::number(value), js::Enumerable);
}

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

void fill(Realm::Internals& in, js::Object& o, Extension extension)
{
    switch (extension) {
    case Extension::AngleInstancedArrays:
        constant(in, o, "VERTEX_ATTRIB_ARRAY_DIVISOR_ANGLE", GL_VERTEX_ATTRIB_ARRAY_DIVISOR_ANGLE);
        ext_method(in, o, "drawArraysInstancedANGLE", 4, [](Call& c) -> Native {
            std::uint32_t const mode = c.u(0);
            std::int32_t const first = c.i(1);
            std::int32_t const count = c.i(2);
            std::int32_t const instances = c.i(3);
            c.gl.draw_arrays(mode, first, count, instances, true);
            return ok();
        });
        ext_method(in, o, "drawElementsInstancedANGLE", 5, [](Call& c) -> Native {
            std::uint32_t const mode = c.u(0);
            std::int32_t const count = c.i(1);
            std::uint32_t const type = c.u(2);
            std::int64_t const offset = c.wide(3);
            std::int32_t const instances = c.i(4);
            c.gl.draw_elements(mode, count, type, offset, instances, true);
            return ok();
        });
        ext_method(in, o, "vertexAttribDivisorANGLE", 2, [](Call& c) -> Native {
            std::uint32_t const index = c.u(0);
            std::uint32_t const divisor = c.u(1);
            c.gl.vertex_attrib_divisor(index, divisor);
            return ok();
        });
        break;
    case Extension::OesVertexArrayObject:
        constant(in, o, "VERTEX_ARRAY_BINDING_OES", GL_VERTEX_ARRAY_BINDING_OES);
        ext_method(in, o, "createVertexArrayOES", 0, [](Call& c) -> Native { return wrap(c.in, c.self, Kind::VertexArray, c.gl.create_vertex_array()); },
            Lost::Null);
        ext_method(in, o, "deleteVertexArrayOES", 1, [](Call& c) -> Native {
            auto const array = c.object<VertexArray>(0, Kind::VertexArray, true);
            if (c.failed || !array)
                return ok();
            if (array->context != c.gl.id())
                c.error(GL_INVALID_OPERATION, "the object belongs to another context");
            else
                c.gl.delete_vertex_array(array);
            return ok();
        });
        ext_method(in, o, "isVertexArrayOES", 1, [](Call& c) -> Native {
            auto const array = c.object<VertexArray>(0, Kind::VertexArray, true);
            return js::Value::boolean(!c.failed && array && array->context == c.gl.id() && !array->deleted && array->bound_once);
        }, Lost::False);
        ext_method(in, o, "bindVertexArrayOES", 1, [](Call& c) -> Native {
            auto array = c.object<VertexArray>(0, Kind::VertexArray, true);
            if (!c.failed)
                c.gl.bind_vertex_array(std::move(array));
            return ok();
        });
        break;
    case Extension::OesStandardDerivatives:
        constant(in, o, "FRAGMENT_SHADER_DERIVATIVE_HINT_OES", GL_FRAGMENT_SHADER_DERIVATIVE_HINT_OES);
        break;
    case Extension::WebglDrawBuffers:
        for (std::uint32_t i = 0; i < 16; ++i) {
            constant(in, o, ("COLOR_ATTACHMENT" + std::to_string(i) + "_WEBGL").c_str(), GL_COLOR_ATTACHMENT0 + i);
            constant(in, o, ("DRAW_BUFFER" + std::to_string(i) + "_WEBGL").c_str(), GL_DRAW_BUFFER0 + i);
        }
        constant(in, o, "MAX_COLOR_ATTACHMENTS_WEBGL", GL_MAX_COLOR_ATTACHMENTS_WEBGL);
        constant(in, o, "MAX_DRAW_BUFFERS_WEBGL", GL_MAX_DRAW_BUFFERS_WEBGL);
        ext_method(in, o, "drawBuffersWEBGL", 1, [](Call& c) -> Native {
            auto const buffers = enums_of(c, c.arg(0));
            if (!buffers)
                return std::nullopt;
            c.gl.draw_buffers(*buffers);
            return ok();
        });
        break;
    case Extension::OesTextureHalfFloat:
        constant(in, o, "HALF_FLOAT_OES", GL_HALF_FLOAT_OES);
        break;
    case Extension::WebglDepthTexture:
        constant(in, o, "UNSIGNED_INT_24_8_WEBGL", GL_UNSIGNED_INT_24_8_WEBGL);
        break;
    case Extension::ExtBlendMinmax:
        constant(in, o, "MIN_EXT", GL_MIN_EXT);
        constant(in, o, "MAX_EXT", GL_MAX_EXT);
        break;
    case Extension::ExtSrgb:
        constant(in, o, "SRGB_EXT", GL_SRGB_EXT);
        constant(in, o, "SRGB_ALPHA_EXT", GL_SRGB_ALPHA_EXT);
        constant(in, o, "SRGB8_ALPHA8_EXT", GL_SRGB8_ALPHA8_EXT);
        constant(in, o, "FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING_EXT", GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING_EXT);
        break;
    case Extension::ExtTextureFilterAnisotropic:
        constant(in, o, "TEXTURE_MAX_ANISOTROPY_EXT", GL_TEXTURE_MAX_ANISOTROPY_EXT);
        constant(in, o, "MAX_TEXTURE_MAX_ANISOTROPY_EXT", GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT);
        break;
    case Extension::WebglColorBufferFloat:
        constant(in, o, "RGBA32F_EXT", GL_RGBA32F_EXT);
        constant(in, o, "FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE_EXT", GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE_EXT);
        constant(in, o, "UNSIGNED_NORMALIZED_EXT", GL_UNSIGNED_NORMALIZED_EXT);
        break;
    case Extension::ExtColorBufferHalfFloat:
        constant(in, o, "RGBA16F_EXT", GL_RGBA16F_EXT);
        constant(in, o, "RGB16F_EXT", GL_RGB16F_EXT);
        constant(in, o, "FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE_EXT", GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE_EXT);
        constant(in, o, "UNSIGNED_NORMALIZED_EXT", GL_UNSIGNED_NORMALIZED_EXT);
        break;
    case Extension::WebglCompressedTextureS3tc:
        constant(in, o, "COMPRESSED_RGB_S3TC_DXT1_EXT", GL_COMPRESSED_RGB_S3TC_DXT1_EXT);
        constant(in, o, "COMPRESSED_RGBA_S3TC_DXT1_EXT", GL_COMPRESSED_RGBA_S3TC_DXT1_EXT);
        constant(in, o, "COMPRESSED_RGBA_S3TC_DXT3_EXT", GL_COMPRESSED_RGBA_S3TC_DXT3_EXT);
        constant(in, o, "COMPRESSED_RGBA_S3TC_DXT5_EXT", GL_COMPRESSED_RGBA_S3TC_DXT5_EXT);
        break;
    case Extension::WebglCompressedTextureS3tcSrgb:
        constant(in, o, "COMPRESSED_SRGB_S3TC_DXT1_EXT", GL_COMPRESSED_SRGB_S3TC_DXT1_EXT);
        constant(in, o, "COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT", GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT);
        constant(in, o, "COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT", GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT);
        constant(in, o, "COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT", GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT);
        break;
    case Extension::WebglCompressedTextureEtc:
        constant(in, o, "COMPRESSED_R11_EAC", GL_COMPRESSED_R11_EAC);
        constant(in, o, "COMPRESSED_SIGNED_R11_EAC", GL_COMPRESSED_SIGNED_R11_EAC);
        constant(in, o, "COMPRESSED_RG11_EAC", GL_COMPRESSED_RG11_EAC);
        constant(in, o, "COMPRESSED_SIGNED_RG11_EAC", GL_COMPRESSED_SIGNED_RG11_EAC);
        constant(in, o, "COMPRESSED_RGB8_ETC2", GL_COMPRESSED_RGB8_ETC2);
        constant(in, o, "COMPRESSED_SRGB8_ETC2", GL_COMPRESSED_SRGB8_ETC2);
        constant(in, o, "COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2", GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2);
        constant(in, o, "COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2", GL_COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2);
        constant(in, o, "COMPRESSED_RGBA8_ETC2_EAC", GL_COMPRESSED_RGBA8_ETC2_EAC);
        constant(in, o, "COMPRESSED_SRGB8_ALPHA8_ETC2_EAC", GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC);
        break;
    case Extension::WebglCompressedTextureAstc: {
        char const* const sizes[14] = { "4x4", "5x4", "5x5", "6x5", "6x6", "8x5", "8x6", "8x8", "10x5", "10x6", "10x8", "10x10", "12x10", "12x12" };
        for (std::uint32_t i = 0; i < 14; ++i) {
            constant(in, o, (std::string("COMPRESSED_RGBA_ASTC_") + sizes[i] + "_KHR").c_str(), GL_COMPRESSED_RGBA_ASTC_4x4_KHR + i);
            constant(in, o, (std::string("COMPRESSED_SRGB8_ALPHA8_ASTC_") + sizes[i] + "_KHR").c_str(), GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR + i);
        }
        ext_method(in, o, "getSupportedProfiles", 0, [](Call& c) -> Native {
            js::Interpreter::Roots const roots(c.interp);
            js::Value const ldr = c.interp.root(c.in.string("ldr"));
            js::Value const profiles[1] = { ldr };
            return js::Value::object(c.interp.new_array(profiles));
        });
        break;
    }
    case Extension::WebglDebugRendererInfo:
        constant(in, o, "UNMASKED_VENDOR_WEBGL", GL_UNMASKED_VENDOR_WEBGL);
        constant(in, o, "UNMASKED_RENDERER_WEBGL", GL_UNMASKED_RENDERER_WEBGL);
        break;
    case Extension::WebglLoseContext:
        // Its two methods answer a lost context too: defined on their own.
        define_operation(in.interpreter, o, "loseContext", 0,
            js::NativeFunction::Callback([](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                auto* const object = object_as<ExtensionObject>(this_value);
                if (!object)
                    return interp.throw_type_error("Illegal invocation");
                ContextObject& self = *object->context;
                if (self.is_lost()) {
                    self.errors.push_back(GL_INVALID_OPERATION);
                    return js::Value::undefined();
                }
                lose_context(internals_of(interp), self, true);
                return js::Value::undefined();
            }));
        define_operation(in.interpreter, o, "restoreContext", 0,
            js::NativeFunction::Callback([](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                auto* const object = object_as<ExtensionObject>(this_value);
                if (!object)
                    return interp.throw_type_error("Illegal invocation");
                ContextObject& self = *object->context;
                // Only a context this extension lost, whose page said at
                // the loss that it would take it back.
                if (!self.lost) {
                    if (self.context)
                        self.context->error(GL_INVALID_OPERATION, "restoreContext: the context is not lost");
                    return js::Value::undefined();
                }
                if (self.restore_pending)
                    return js::Value::undefined();
                if (!self.lost_by_extension || !self.restorable) {
                    self.errors.push_back(GL_INVALID_OPERATION);
                    return js::Value::undefined();
                }
                restore_context(internals_of(interp), self);
                return js::Value::undefined();
            }));
        break;
    default:
        break;
    }
}

}

void install_extension_interfaces(Realm::Internals&)
{
    // Extension objects have no interface objects of their own: each is
    // made with its members when a context is first asked for it.
}

js::Value extension_object(Call& c, Extension extension)
{
    auto const index = static_cast<std::size_t>(extension);
    if (c.self.extensions[index])
        return js::Value::object(c.self.extensions[index]);
    c.gl.enable(extension);
    js::Interpreter::Roots const roots(c.interp);
    auto* const made = c.interp.heap().allocate<ExtensionObject>(c.interp.intrinsics().object_prototype, c.self, extension);
    c.interp.root(js::Value::object(made));
    c.self.extensions[index] = made;
    fill(c.in, *made, extension);
    return js::Value::object(made);
}

}
