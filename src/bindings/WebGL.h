#pragma once

// What the WebGL bindings' files share: the script objects that stand for
// a context and for what it makes, and how a call's arguments are read.
// The GL state itself is gpu/gl's (gpu/gl/Context.h), which knows nothing
// of script; here its values and errors are carried to and from a page.

#include "bindings/Internal.h"
#include "gpu/gl/Context.h"

#include "js/Object.h"
#include "js/Runtime.h"

#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace sashfold::bindings::webgl {

namespace gl = gpu::gl;

class ContextObject;

// The kinds of object a context makes, each its own interface.
enum class Kind : std::uint8_t {
    Buffer,
    Framebuffer,
    Program,
    Renderbuffer,
    Shader,
    Texture,
    VertexArray,
    Query,
    Sampler,
    Sync,
    TransformFeedback,
};

char const* interface_name(Kind kind);

class ObjectWrapper;

// The wrappers of one context's objects that are alive: the context keeps
// those the GL state still holds, so that what a page reads back of a
// binding is the object it bound, whatever else it dropped.
struct Registry {
    std::vector<ObjectWrapper*> wrappers;
};

// A WebGLBuffer, WebGLTexture and so on: the GL state's object, held.
class ObjectWrapper final : public js::Object {
public:
    ObjectWrapper(js::Object* prototype, Kind the_kind, std::shared_ptr<gl::Object> the_object, std::shared_ptr<Registry> the_registry)
        : Object(prototype, Class::Host)
        , kind(the_kind)
        , object(std::move(the_object))
        , registry(std::move(the_registry))
    {
        object->wrapper = this;
        registry->wrappers.push_back(this);
    }
    ~ObjectWrapper() override
    {
        if (object->wrapper == this)
            object->wrapper = nullptr;
        std::erase(registry->wrappers, this);
    }
    Kind kind;
    std::shared_ptr<gl::Object> object;
    std::shared_ptr<Registry> registry;
};

// A WebGLUniformLocation: a place in one link of one program.
class LocationObject final : public js::Object {
public:
    LocationObject(js::Object* prototype, std::shared_ptr<gl::Program> the_program, std::uint64_t the_serial, int the_location)
        : Object(prototype, Class::Host)
        , program(std::move(the_program))
        , serial(the_serial)
        , location(the_location)
    {
    }
    std::shared_ptr<gl::Program> program;
    std::uint64_t serial;
    int location;
};

// A WebGLActiveInfo.
class ActiveInfoObject final : public js::Object {
public:
    ActiveInfoObject(js::Object* prototype, std::string the_name, int the_size, std::uint32_t the_type)
        : Object(prototype, Class::Host)
        , name(std::move(the_name))
        , size(the_size)
        , type(the_type)
    {
    }
    std::string name;
    int size;
    std::uint32_t type;
};

// A WebGLShaderPrecisionFormat.
class PrecisionObject final : public js::Object {
public:
    PrecisionObject(js::Object* prototype, int minimum, int maximum, int the_precision)
        : Object(prototype, Class::Host)
        , range_min(minimum)
        , range_max(maximum)
        , precision(the_precision)
    {
    }
    int range_min;
    int range_max;
    int precision;
};

// An extension's object, as getExtension hands it out.
class ExtensionObject final : public js::Object {
public:
    ExtensionObject(js::Object* prototype, ContextObject& the_context, gl::Extension the_extension)
        : Object(prototype, Class::Host)
        , context(&the_context)
        , extension(the_extension)
    {
    }
    ContextObject* context;
    gl::Extension extension;
    void trace(js::Tracer& tracer) override;
};

// A WebGLRenderingContext or WebGL2RenderingContext.
class ContextObject final : public js::Object {
public:
    ContextObject(js::Object* prototype, NodeWrapper& the_canvas, int the_version)
        : Object(prototype, Class::Host)
        , canvas(&the_canvas)
        , version(the_version)
        , registry(std::make_shared<Registry>())
    {
    }
    ~ContextObject() override;

    NodeWrapper* canvas;
    int version;
    gl::ContextAttributes asked; // what getContext was given
    // unpackColorSpace is display-p3: a picture's colors, sRGB as all here
    // are, are put into that space on their way into a texture.
    bool unpack_display_p3 = false;
    // The GL state; none while the context is lost.
    std::unique_ptr<gl::Context> context;
    std::shared_ptr<Registry> registry;
    std::array<js::Object*, static_cast<std::size_t>(gl::Extension::Count)> extensions {};
    // Lost: by the device, by WEBGL_lose_context, or as the oldest of too
    // many. CONTEXT_LOST_WEBGL is answered by getError once.
    bool lost = false;
    bool lost_by_extension = false;
    bool lost_error_pending = false;
    // The page's webglcontextlost handler prevented the default: the
    // context may be restored.
    bool restorable = false;
    bool restore_pending = false;
    // The count of the drawing buffer's changes that the canvas's bitmap has.
    std::uint64_t presented_change = 0;
    int console_messages = 0;
    bool turn_task_pending = false;
    // Errors the bindings raise themselves, in front of the GL state's.
    std::vector<std::uint32_t> errors;

    bool is_lost() const { return lost || !context; }
    void trace(js::Tracer& tracer) override;
};

// --- A call's arguments -------------------------------------------------------------

template<typename T>
T* object_as(js::Value const& value)
{
    return value.is_object() ? dynamic_cast<T*>(value.as_object()) : nullptr;
}

// One call into a context: the arguments read as WebIDL converts them. A
// conversion that throws leaves the exception pending and `failed` set;
// every reader after it answers nothing, and the call returns at once.
struct Call {
    Realm::Internals& in;
    js::Interpreter& interp;
    ContextObject& self;
    gl::Context& gl;
    Args args;
    char const* name;
    bool failed = false;

    js::Value arg(std::size_t i) const { return js::argument(args, i); }
    bool has(std::size_t i) const { return i < args.size() && !args[i].is_undefined(); }
    double number(std::size_t i);
    std::uint32_t u(std::size_t i); // GLenum, GLuint, GLbitfield
    std::int32_t i(std::size_t i); // GLint, GLsizei
    std::int64_t wide(std::size_t i); // GLintptr, GLsizeiptr, GLint64
    float f(std::size_t i); // GLfloat, GLclampf
    bool b(std::size_t i) const { return js::Interpreter::to_boolean(arg(i)); }
    std::string text(std::size_t i); // DOMString
    // An object of the context's, or null where the IDL allows it; a
    // TypeError for anything else.
    template<typename T>
    std::shared_ptr<T> object(std::size_t i, Kind kind, bool nullable);
    std::shared_ptr<gl::Object> any_object(std::size_t i, Kind kind, bool nullable);
    LocationObject* location(std::size_t i);
    Native type_error(std::string const& what);
    // An error the bindings find themselves.
    void error(std::uint32_t code, char const* why);
};

template<typename T>
std::shared_ptr<T> Call::object(std::size_t index, Kind kind, bool nullable)
{
    return std::static_pointer_cast<T>(any_object(index, kind, nullable));
}

// Bytes a page handed in as an ArrayBuffer, a typed array or a DataView.
struct View {
    std::uint8_t* data = nullptr;
    std::size_t size = 0;
    bool is_array = false; // a typed array, whose element type is `type`
    js::ElementType type = js::ElementType::Uint8;
    std::size_t element = 1;
    bool found = false;
};
// The bytes of a value that is one of those; `found` false for any other.
View view_of(js::Value const& value);

// A sequence of numbers: a typed array of the right kind as it is, or any
// iterable, converted. Nullopt with the exception pending.
std::optional<std::vector<float>> floats_of(Call& call, js::Value const& value);
std::optional<std::vector<std::int32_t>> ints_of(Call& call, js::Value const& value, bool is_unsigned);

// A value of the GL state's as script sees it.
Native to_js(Call& call, gl::Param const& value);
// The wrapper of one of the context's objects: the one it has, or a new one.
js::Value wrap(Realm::Internals& in, ContextObject& self, Kind kind, std::shared_ptr<gl::Object> object);

// How a method is defined: its name, the arguments it requires, whether it
// is WebGL 2's alone, what it answers while the context is lost, and the
// function.
enum class Lost : std::uint8_t { Undefined, Null, False, MinusOne, Zero, Unsupported };
using Body = Native (*)(Call&);
void method(Realm::Internals& in, js::Object& prototype, char const* name, int length, Body body, Lost lost = Lost::Undefined);

inline Native ok()
{
    return js::Value::undefined();
}

// An object handed to a call is one the context can use now.
template<typename T>
bool valid(Call& call, std::shared_ptr<T> const& object)
{
    return !call.failed && call.gl.usable(object.get(), false, call.name);
}

// Whether a typed array is of the kind pixels of a type come in.
bool pixel_view_matches(std::uint32_t type, View const& view, bool webgl2);
// A TexImageSource's picture for a texture; false when the call is over —
// an exception thrown (a picture of another origin among them), or an
// error set for a source with nothing in it.
bool source_picture_of(Call& call, js::Value const& source, TexturePicture& out);
// The part of a typed array a WebGL 2 call names by an offset and a length
// in elements; false with an error set when it reaches outside.
bool sub_view(Call& call, View& view, std::size_t offset_at, std::size_t length_at);

// The methods, by file.
void install_webgl1_calls(Realm::Internals& in, js::Object& prototype, bool webgl2);
void install_webgl2_calls(Realm::Internals& in, js::Object& prototype);
void install_extension_interfaces(Realm::Internals& in);
js::Value extension_object(Call& call, gl::Extension extension);

// After a call: errors said on the console (a few), and a context whose
// device is gone told so.
void after_call(Realm::Internals& in, ContextObject& self);
void lose_context(Realm::Internals& in, ContextObject& self, bool by_extension);
void restore_context(Realm::Internals& in, ContextObject& self);
// The next turn of the page's loop is told to the GL state, which shows
// queries' results and syncs' signals only from then.
void await_turn(Realm::Internals& in, ContextObject& self);

}
