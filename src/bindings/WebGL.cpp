#include "bindings/WebGL.h"

#include "bindings/NodeSupport.h"
#include "dom/Dom.h"
#include "js/Strings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>

// WebGL as a page sees it (the WebGL 1.0 and 2.0 specifications): a
// canvas's context made and kept, lost and restored; the interfaces of the
// context and of what it makes; and how its values cross to script. The
// calls themselves are in WebGLCalls.cpp and WebGL2Calls.cpp, the
// extensions in WebGLExtensions.cpp.
//
// A context draws on its page's thread through the GL state of gpu/gl. Its
// picture reaches the page when the canvas's bitmap is read (Canvas.cpp):
// the drawing buffer is read back, turned the right way up and
// premultiplied.

namespace sashfold::bindings {

namespace webgl {

namespace {

// How many contexts a page's thread may have alive: one more loses the
// oldest, as browsers do.
constexpr std::size_t most_contexts = 16;
// How many of a context's errors are said on the console.
constexpr int most_messages = 32;

std::vector<ContextObject*>& live_contexts()
{
    thread_local std::vector<ContextObject*> live;
    return live;
}

char const* prototype_name(Kind kind)
{
    return interface_name(kind);
}

dom::Element* canvas_of(ContextObject const& self)
{
    if (!self.canvas || self.canvas->detached() || !self.canvas->node().is_element())
        return nullptr;
    return &static_cast<dom::Element&>(self.canvas->node());
}

std::pair<int, int> canvas_size_of(dom::Element const& canvas)
{
    auto const dimension = [&](std::string_view name, int fallback) {
        dom::Attr const* const attribute = canvas.find_attribute(name);
        if (!attribute)
            return fallback;
        std::optional<double> const value = parse_html_non_negative_integer(attribute->value);
        if (!value || *value > 2147483647.0)
            return fallback;
        return static_cast<int>(*value);
    };
    return { dimension("width", 300), dimension("height", 150) };
}

void fire(Realm::Internals& in, ContextObject& self, std::string_view type, std::string_view status, bool& prevented)
{
    prevented = false;
    if (!self.canvas || self.canvas->detached())
        return;
    js::Interpreter::Roots const roots(in.interpreter);
    EventObject* const event = in.new_event("WebGLContextEvent", type, false, true);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->message = std::string(status);
    in.dispatch(*event, self.canvas);
    prevented = event->default_prevented;
}

bool make_gl(ContextObject& self, int width, int height, std::string& error)
{
    std::shared_ptr<gpu::gl::Gpu> gpu = gpu::gl::Gpu::shared(error);
    if (!gpu)
        return false;
    self.context = gl::Context::create(std::move(gpu), self.version, self.asked, width, height, error);
    return self.context != nullptr;
}

}

char const* interface_name(Kind kind)
{
    switch (kind) {
    case Kind::Buffer:
        return "WebGLBuffer";
    case Kind::Framebuffer:
        return "WebGLFramebuffer";
    case Kind::Program:
        return "WebGLProgram";
    case Kind::Renderbuffer:
        return "WebGLRenderbuffer";
    case Kind::Shader:
        return "WebGLShader";
    case Kind::Texture:
        return "WebGLTexture";
    case Kind::VertexArray:
        return "WebGLVertexArrayObject";
    case Kind::Query:
        return "WebGLQuery";
    case Kind::Sampler:
        return "WebGLSampler";
    case Kind::Sync:
        return "WebGLSync";
    case Kind::TransformFeedback:
        return "WebGLTransformFeedback";
    }
    return "WebGLObject";
}

ContextObject::~ContextObject()
{
    std::erase(live_contexts(), this);
}

void ContextObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    tracer.visit(canvas);
    for (js::Object* const extension : extensions)
        tracer.visit(extension);
    // What the GL state still holds — bound, attached, in use — keeps its
    // wrapper, and with it whatever a page hung on that.
    for (ObjectWrapper* const wrapper : registry->wrappers) {
        if (wrapper->object.use_count() > 1)
            tracer.visit(wrapper);
    }
}

void ExtensionObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    tracer.visit(context);
}

// --- Arguments ------------------------------------------------------------------------

double Call::number(std::size_t index)
{
    if (failed)
        return 0;
    std::optional<double> const value = interp.to_number(arg(index));
    if (!value) {
        failed = true;
        return 0;
    }
    return *value;
}

std::uint32_t Call::u(std::size_t index)
{
    return js::Interpreter::double_to_uint32(number(index));
}

std::int32_t Call::i(std::size_t index)
{
    return js::Interpreter::double_to_int32(number(index));
}

std::int64_t Call::wide(std::size_t index)
{
    // WebIDL's long long: the integer part, modulo 2^64.
    double const value = number(index);
    if (!std::isfinite(value))
        return 0;
    double const whole = std::trunc(value);
    if (whole >= 9223372036854775808.0 || whole < -9223372036854775808.0)
        return static_cast<std::int64_t>(static_cast<std::uint64_t>(std::fmod(whole, 18446744073709551616.0)));
    return static_cast<std::int64_t>(whole);
}

float Call::f(std::size_t index)
{
    return static_cast<float>(number(index));
}

std::string Call::text(std::size_t index)
{
    if (failed)
        return {};
    std::optional<std::string> value = in.to_utf8(arg(index));
    if (!value) {
        failed = true;
        return {};
    }
    return std::move(*value);
}

Native Call::type_error(std::string const& what)
{
    failed = true;
    return interp.throw_type_error("Failed to execute '" + std::string(name) + "' on '"
        + (self.version == 2 ? "WebGL2RenderingContext" : "WebGLRenderingContext") + "': " + what);
}

void Call::error(std::uint32_t code, char const* why)
{
    gl.error(code, std::string(name) + ": " + why);
}

std::shared_ptr<gl::Object> Call::any_object(std::size_t index, Kind kind, bool nullable)
{
    if (failed)
        return nullptr;
    js::Value const value = arg(index);
    if (value.is_null() || value.is_undefined()) {
        if (!nullable)
            type_error("parameter " + std::to_string(index + 1) + " is not of type '" + interface_name(kind) + "'.");
        return nullptr;
    }
    auto* const wrapper = object_as<ObjectWrapper>(value);
    if (!wrapper || wrapper->kind != kind) {
        type_error("parameter " + std::to_string(index + 1) + " is not of type '" + interface_name(kind) + "'.");
        return nullptr;
    }
    return wrapper->object;
}

LocationObject* Call::location(std::size_t index)
{
    if (failed)
        return nullptr;
    js::Value const value = arg(index);
    if (value.is_null() || value.is_undefined())
        return nullptr;
    auto* const found = object_as<LocationObject>(value);
    if (!found)
        type_error("parameter " + std::to_string(index + 1) + " is not of type 'WebGLUniformLocation'.");
    return found;
}

View view_of(js::Value const& value)
{
    View view;
    if (!value.is_object())
        return view;
    js::Object* const object = value.as_object();
    if (auto* array = dynamic_cast<js::TypedArrayObject*>(object)) {
        view.found = true;
        view.is_array = true;
        view.type = array->element_type();
        view.element = array->element_size();
        if (array->buffer() && !array->buffer()->is_detached() && !array->is_out_of_bounds()) {
            view.data = array->buffer()->data() + array->byte_offset();
            view.size = array->byte_length();
        }
        return view;
    }
    if (auto* data = dynamic_cast<js::DataViewObject*>(object)) {
        view.found = true;
        if (data->buffer() && !data->buffer()->is_detached() && !data->is_out_of_bounds()) {
            view.data = data->buffer()->data() + data->byte_offset();
            view.size = data->view_byte_length();
        }
        return view;
    }
    if (auto* buffer = dynamic_cast<js::ArrayBufferObject*>(object)) {
        view.found = true;
        if (!buffer->is_detached()) {
            view.data = buffer->data();
            view.size = buffer->byte_length();
        }
        return view;
    }
    return view;
}

namespace {

// The numbers of an iterable, each converted; nullopt with the exception
// pending.
std::optional<std::vector<double>> numbers_of_sequence(Call& call, js::Value const& value)
{
    if (!value.is_object()) {
        call.type_error("the value is not a sequence of numbers.");
        return std::nullopt;
    }
    if (auto* array = dynamic_cast<js::TypedArrayObject*>(value.as_object())) {
        std::vector<double> out;
        std::size_t const length = array->length();
        out.reserve(length);
        for (std::size_t i = 0; i < length; ++i) {
            js::Value const element = array->get_element(i);
            out.push_back(element.is_number() ? element.as_number() : 0);
        }
        return out;
    }
    std::optional<std::vector<js::Value>> const list = call.interp.iterable_to_list(value);
    if (!list) {
        call.failed = true;
        return std::nullopt;
    }
    std::vector<double> out;
    out.reserve(list->size());
    for (js::Value const& element : *list) {
        std::optional<double> const number = call.interp.to_number(element);
        if (!number) {
            call.failed = true;
            return std::nullopt;
        }
        out.push_back(*number);
    }
    return out;
}

}

std::optional<std::vector<float>> floats_of(Call& call, js::Value const& value)
{
    if (call.failed)
        return std::nullopt;
    View const view = view_of(value);
    if (view.found && view.is_array && view.type == js::ElementType::Float32) {
        std::vector<float> out(view.size / 4);
        if (view.size != 0)
            std::memcpy(out.data(), view.data, out.size() * 4);
        return out;
    }
    std::optional<std::vector<double>> const numbers = numbers_of_sequence(call, value);
    if (!numbers)
        return std::nullopt;
    std::vector<float> out(numbers->size());
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<float>((*numbers)[i]);
    return out;
}

std::optional<std::vector<std::int32_t>> ints_of(Call& call, js::Value const& value, bool is_unsigned)
{
    if (call.failed)
        return std::nullopt;
    View const view = view_of(value);
    if (view.found && view.is_array && view.type == (is_unsigned ? js::ElementType::Uint32 : js::ElementType::Int32)) {
        std::vector<std::int32_t> out(view.size / 4);
        if (view.size != 0)
            std::memcpy(out.data(), view.data, out.size() * 4);
        return out;
    }
    std::optional<std::vector<double>> const numbers = numbers_of_sequence(call, value);
    if (!numbers)
        return std::nullopt;
    std::vector<std::int32_t> out(numbers->size());
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = is_unsigned ? static_cast<std::int32_t>(js::Interpreter::double_to_uint32((*numbers)[i])) : js::Interpreter::double_to_int32((*numbers)[i]);
    return out;
}

js::Value wrap(Realm::Internals& in, ContextObject& self, Kind kind, std::shared_ptr<gl::Object> object)
{
    if (!object)
        return js::Value::null();
    if (object->wrapper)
        return js::Value::object(static_cast<ObjectWrapper*>(object->wrapper));
    return js::Value::object(in.interpreter.heap().allocate<ObjectWrapper>(in.prototype(prototype_name(kind)), kind, std::move(object), self.registry));
}

Native to_js(Call& call, gl::Param const& value)
{
    js::Interpreter& interp = call.interp;
    auto const typed = [&](js::ElementType type) -> Native {
        std::optional<js::TypedArrayObject*> const array = js::new_typed_array(interp, type, static_cast<double>(value.numbers.size()));
        if (!array) {
            call.failed = true;
            return std::nullopt;
        }
        for (std::size_t i = 0; i < value.numbers.size(); ++i)
            (*array)->set_element(i, value.numbers[i]);
        return js::Value::object(*array);
    };
    switch (value.kind) {
    case gl::Param::Kind::Null:
        return js::Value::null();
    case gl::Param::Kind::Bool:
        return js::Value::boolean(value.boolean);
    case gl::Param::Kind::Int:
        return js::Value::number(static_cast<double>(value.integer));
    case gl::Param::Kind::Uint:
        return js::Value::number(static_cast<double>(static_cast<std::uint64_t>(value.integer)));
    case gl::Param::Kind::Float:
        return js::Value::number(value.number);
    case gl::Param::Kind::String:
        return call.in.string(value.text);
    case gl::Param::Kind::Floats:
        return typed(js::ElementType::Float32);
    case gl::Param::Kind::Ints:
        return typed(js::ElementType::Int32);
    case gl::Param::Kind::Uints:
        return typed(js::ElementType::Uint32);
    case gl::Param::Kind::Bools:
    case gl::Param::Kind::Numbers: {
        js::Interpreter::Roots const roots(interp);
        std::vector<js::Value> elements;
        if (value.kind == gl::Param::Kind::Bools) {
            for (bool const one : value.booleans)
                elements.push_back(js::Value::boolean(one));
        } else {
            for (double const one : value.numbers)
                elements.push_back(js::Value::number(one));
        }
        return js::Value::object(interp.new_array(elements));
    }
    case gl::Param::Kind::Object:
        // An object the page holds no wrapper of any more is one it
        // cannot have bound: only the context's own (the default vertex
        // array) are without one.
        if (value.object && value.object->wrapper)
            return js::Value::object(static_cast<ObjectWrapper*>(value.object->wrapper));
        return js::Value::null();
    }
    return js::Value::null();
}

// --- Calls, loss and restoring --------------------------------------------------------

void after_call(Realm::Internals& in, ContextObject& self)
{
    if (!self.context)
        return;
    if (self.context->has_messages()) {
        for (std::string const& message : self.context->take_messages()) {
            if (self.console_messages < most_messages)
                in.console("warning", message);
            else if (self.console_messages == most_messages)
                in.console("warning", "WebGL: too many errors: no more of this context's are said here.");
            ++self.console_messages;
        }
    }
    if (self.context->lost())
        lose_context(in, self, false);
}

void await_turn(Realm::Internals& in, ContextObject& self)
{
    if (self.turn_task_pending)
        return;
    self.turn_task_pending = true;
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(&self));
    in.post_task([held] {
        auto* const context = object_as<ContextObject>(held->value());
        if (!context)
            return;
        context->turn_task_pending = false;
        if (context->context)
            context->context->new_turn();
    });
}

void lose_context(Realm::Internals& in, ContextObject& self, bool by_extension)
{
    if (self.lost)
        return;
    self.lost = true;
    self.lost_by_extension = by_extension;
    self.errors.assign(1, gl::GL_CONTEXT_LOST_WEBGL);
    self.restorable = false;
    // The GL state goes with everything it made; what the page still
    // holds of it is refused from here on.
    self.context.reset();
    std::erase(live_contexts(), &self);
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(&self));
    in.post_task([&in, held] {
        auto* const context = object_as<ContextObject>(held->value());
        if (!context || !context->lost)
            return;
        Realm::Internals::Entry const entry(in);
        bool prevented = false;
        fire(in, *context, "webglcontextlost", "", prevented);
        context->restorable = prevented;
        // A context the device lost comes back by itself when the page
        // said it can take it; one lost by the extension waits to be asked.
        if (prevented && !context->lost_by_extension)
            restore_context(in, *context);
    });
}

void restore_context(Realm::Internals& in, ContextObject& self)
{
    if (!self.lost || self.restore_pending)
        return;
    self.restore_pending = true;
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(&self));
    in.post_task([&in, held] {
        auto* const context = object_as<ContextObject>(held->value());
        if (!context)
            return;
        context->restore_pending = false;
        if (!context->lost)
            return;
        Realm::Internals::Entry const entry(in);
        dom::Element const* const canvas = canvas_of(*context);
        std::pair<int, int> const size = canvas ? canvas_size_of(*canvas) : std::pair { 300, 150 };
        std::string error;
        bool prevented = false;
        if (!make_gl(*context, size.first, size.second, error)) {
            fire(in, *context, "webglcontextcreationerror", error, prevented);
            return;
        }
        context->lost = false;
        context->lost_by_extension = false;
        context->lost_error_pending = false;
        // The extensions are asked for again, each a new object; the one
        // that restored the context is the one the page holds.
        js::Object* const restorer = context->extensions[static_cast<std::size_t>(gl::Extension::WebglLoseContext)];
        context->extensions = {};
        context->extensions[static_cast<std::size_t>(gl::Extension::WebglLoseContext)] = restorer;
        context->errors.clear();
        context->presented_change = 0;
        live_contexts().push_back(context);
        fire(in, *context, "webglcontextrestored", "", prevented);
    });
}

namespace {

// A member that answers whether the context is lost or not.
using Always = Native (*)(Realm::Internals&, ContextObject&, Args);

// Every member of the two context interfaces, once for the process: a
// member is defined in a realm as a description that names its record
// here by number, so a realm that never calls it makes nothing for it.
// Records are only ever added, and read by number below the count.
struct MemberRecord {
    char const* name = nullptr;
    Body body = nullptr;
    Always always = nullptr;
    Lost lost = Lost::Undefined;
};
constexpr std::size_t most_members = 1024;
std::array<MemberRecord, most_members> member_records;
std::atomic<std::uint32_t> member_count { 0 };
std::mutex member_lock;

std::uint32_t record_of(char const* name, Body body, Always always_body, Lost lost)
{
    std::lock_guard const guard(member_lock);
    std::uint32_t const count = member_count.load();
    for (std::uint32_t i = 0; i < count; ++i) {
        MemberRecord const& known = member_records[i];
        if (known.body == body && known.always == always_body && known.lost == lost && std::string_view(known.name) == name)
            return i;
    }
    if (count >= most_members)
        return 0;
    member_records[count] = { name, body, always_body, lost };
    member_count.store(count + 1);
    return count;
}

MemberRecord const* record_called(js::Interpreter& interp)
{
    js::NativeFunction const* const native = interp.active_native();
    if (native == nullptr || native->spec() == nullptr || native->spec()->datum >= member_count.load())
        return nullptr;
    return &member_records[native->spec()->datum];
}

Native call_member(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    MemberRecord const* const record = record_called(interp);
    auto* const self = object_as<ContextObject>(this_value);
    if (!self || !record)
        return interp.throw_type_error("Illegal invocation");
    Realm::Internals& internals = internals_of(interp);
    if (self->is_lost()) {
        switch (record->lost) {
        case Lost::Null: {
            // A lost context still makes objects: ones that belong to no
            // context, which every call refuses.
            std::string_view const name = record->name;
            std::shared_ptr<gl::Object> made;
            Kind kind = Kind::Buffer;
            if (name == "createBuffer") {
                made = std::make_shared<gl::Buffer>();
            } else if (name == "createFramebuffer") {
                made = std::make_shared<gl::Framebuffer>();
                kind = Kind::Framebuffer;
            } else if (name == "createProgram") {
                made = std::make_shared<gl::Program>();
                kind = Kind::Program;
            } else if (name == "createRenderbuffer") {
                made = std::make_shared<gl::Renderbuffer>();
                kind = Kind::Renderbuffer;
            } else if (name == "createShader") {
                made = std::make_shared<gl::Shader>();
                kind = Kind::Shader;
            } else if (name == "createTexture") {
                made = std::make_shared<gl::Texture>();
                kind = Kind::Texture;
            } else if (name == "createVertexArray") {
                made = std::make_shared<gl::VertexArray>();
                kind = Kind::VertexArray;
            } else if (name == "createQuery") {
                made = std::make_shared<gl::Query>();
                kind = Kind::Query;
            } else if (name == "createSampler") {
                made = std::make_shared<gl::Sampler>();
                kind = Kind::Sampler;
            } else if (name == "createTransformFeedback") {
                made = std::make_shared<gl::TransformFeedback>();
                kind = Kind::TransformFeedback;
            }
            if (made)
                return wrap(internals, *self, kind, std::move(made));
            return js::Value::null();
        }
        case Lost::False:
            return js::Value::boolean(false);
        case Lost::MinusOne:
            return js::Value::number(-1);
        case Lost::Zero:
            return js::Value::number(0);
        case Lost::Unsupported:
            return js::Value::number(gl::GL_FRAMEBUFFER_UNSUPPORTED);
        case Lost::Undefined:
            break;
        }
        return js::Value::undefined();
    }
    Call call { internals, interp, *self, *self->context, args, record->name };
    Native const result = record->body(call);
    after_call(internals, *self);
    if (call.failed)
        return std::nullopt;
    return result;
}

Native call_always(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    MemberRecord const* const record = record_called(interp);
    auto* const self = object_as<ContextObject>(this_value);
    if (!self || !record)
        return interp.throw_type_error("Illegal invocation");
    return record->always(internals_of(interp), *self, args);
}

void always(Realm::Internals& in, js::Object& prototype, char const* name, int length, Always body)
{
    define_plain_operation(in.interpreter, prototype, name, length, call_always, true, MemberKind::Plain, record_of(name, nullptr, body, Lost::Undefined));
}

void attribute(Realm::Internals& in, js::Object& prototype, char const* name, Always body)
{
    define_plain_attribute(in.interpreter, prototype, name, call_always, nullptr, MemberKind::Plain, record_of(name, nullptr, body, Lost::Undefined));
}

}

void method(Realm::Internals& in, js::Object& prototype, char const* name, int length, Body body, Lost lost)
{
    define_plain_operation(in.interpreter, prototype, name, length, call_member, true, MemberKind::Plain, record_of(name, body, nullptr, lost));
}

namespace {

void install_context_members(Realm::Internals& in, js::Object& prototype)
{
    attribute(in, prototype, "canvas", [](Realm::Internals&, ContextObject& self, Args) -> Native {
        return self.canvas && !self.canvas->detached() ? js::Value::object(self.canvas) : js::Value::null();
    });
    attribute(in, prototype, "drawingBufferWidth", [](Realm::Internals&, ContextObject& self, Args) -> Native {
        return js::Value::number(self.context ? self.context->drawing_buffer_width() : 0);
    });
    attribute(in, prototype, "drawingBufferHeight", [](Realm::Internals&, ContextObject& self, Args) -> Native {
        return js::Value::number(self.context ? self.context->drawing_buffer_height() : 0);
    });
    attribute(in, prototype, "drawingBufferColorSpace",
        [](Realm::Internals& internals, ContextObject&, Args) -> Native { return internals.string("srgb"); });
    define_attribute(
        in.interpreter, prototype, "unpackColorSpace",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            auto* const self = object_as<ContextObject>(this_value);
            if (!self)
                return interp.throw_type_error("Illegal invocation");
            return internals_of(interp).string(self->unpack_display_p3 ? "display-p3" : "srgb");
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            auto* const self = object_as<ContextObject>(this_value);
            if (!self)
                return interp.throw_type_error("Illegal invocation");
            std::optional<std::string> const space = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!space)
                return std::nullopt;
            // (A value the enumeration does not have is ignored, as Web IDL
            // has it for an attribute.)
            if (*space == "srgb" || *space == "display-p3")
                self->unpack_display_p3 = *space == "display-p3";
            return js::Value::undefined();
        });
    always(in, prototype, "isContextLost", 0, [](Realm::Internals&, ContextObject& self, Args) -> Native { return js::Value::boolean(self.is_lost()); });
    always(in, prototype, "getError", 0, [](Realm::Internals& internals, ContextObject& self, Args) -> Native {
        // The bindings' own errors come first: that the context was lost
        // (said once), and what was asked of a lost one.
        if (!self.errors.empty()) {
            std::uint32_t const first = self.errors.front();
            self.errors.erase(self.errors.begin());
            return js::Value::number(first);
        }
        if (self.is_lost())
            return js::Value::number(gl::GL_NO_ERROR);
        std::uint32_t const error = self.context->get_error();
        after_call(internals, self);
        return js::Value::number(error);
    });
    always(in, prototype, "getContextAttributes", 0, [](Realm::Internals& internals, ContextObject& self, Args) -> Native {
        if (self.is_lost())
            return js::Value::null();
        js::Interpreter& interp = internals.interpreter;
        js::Interpreter::Roots const roots(interp);
        gl::ContextAttributes const& have = self.context->attributes();
        js::Object* const made = interp.new_object();
        interp.root(js::Value::object(made));
        auto const flag = [&](char const* name, bool value) { made->put(interp.key(name), js::Value::boolean(value)); };
        flag("alpha", have.alpha);
        flag("antialias", have.antialias);
        flag("depth", have.depth);
        flag("desynchronized", have.desynchronized);
        flag("failIfMajorPerformanceCaveat", have.fail_if_major_performance_caveat);
        made->put(interp.key("powerPreference"), internals.string(have.power_preference));
        flag("premultipliedAlpha", have.premultiplied_alpha);
        flag("preserveDrawingBuffer", have.preserve_drawing_buffer);
        flag("stencil", have.stencil);
        flag("xrCompatible", false);
        return js::Value::object(made);
    });
}

Native illegal_constructor(js::Interpreter& interp, Args, js::Object*)
{
    return interp.throw_type_error("Illegal constructor");
}

void install_object_interfaces(Realm::Internals& in)
{
    js::Object* const base = define_interface(in, "WebGLObject", nullptr);
    for (Kind const kind : { Kind::Buffer, Kind::Framebuffer, Kind::Program, Kind::Renderbuffer, Kind::Shader, Kind::Texture, Kind::VertexArray,
             Kind::Query, Kind::Sampler, Kind::Sync, Kind::TransformFeedback })
        define_interface(in, interface_name(kind), base);
    define_interface(in, "WebGLUniformLocation", nullptr);
    js::Object* const active = define_interface(in, "WebGLActiveInfo", nullptr);
    define_getter(in, *active, "name", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const self = object_as<ActiveInfoObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return internals_of(interp).string(self->name);
    });
    define_getter(in, *active, "size", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const self = object_as<ActiveInfoObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::number(self->size);
    });
    define_getter(in, *active, "type", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const self = object_as<ActiveInfoObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::number(self->type);
    });
    js::Object* const precision = define_interface(in, "WebGLShaderPrecisionFormat", nullptr);
    define_getter(in, *precision, "rangeMin", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const self = object_as<PrecisionObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::number(self->range_min);
    });
    define_getter(in, *precision, "rangeMax", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const self = object_as<PrecisionObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::number(self->range_max);
    });
    define_getter(in, *precision, "precision", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const self = object_as<PrecisionObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::number(self->precision);
    });

    // WebGLContextEvent: an Event with why the context was lost or not made.
    js::Object* const event = define_interface(in, "WebGLContextEvent", in.prototype("Event"),
        js::NativeFunction::ConstructCallback([](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            if (args.empty())
                return interp.throw_type_error("Failed to construct 'WebGLContextEvent': 1 argument required, but only 0 present.");
            std::optional<std::string> const type = internals.to_utf8(args[0]);
            if (!type)
                return std::nullopt;
            bool bubbles = false;
            bool cancelable = false;
            std::string status;
            js::Value const init = js::argument(args, 1);
            if (init.is_object()) {
                for (auto const& [name, into] : { std::pair<char const*, bool*> { "bubbles", &bubbles }, std::pair<char const*, bool*> { "cancelable", &cancelable } }) {
                    std::optional<js::Value> const got = interp.get(*init.as_object(), interp.key(name));
                    if (!got)
                        return std::nullopt;
                    *into = js::Interpreter::to_boolean(*got);
                }
                std::optional<js::Value> const got = interp.get(*init.as_object(), interp.key("statusMessage"));
                if (!got)
                    return std::nullopt;
                if (!got->is_undefined()) {
                    std::optional<std::string> text = internals.to_utf8(*got);
                    if (!text)
                        return std::nullopt;
                    status = std::move(*text);
                }
            } else if (!init.is_undefined() && !init.is_null()) {
                return interp.throw_type_error("Failed to construct 'WebGLContextEvent': parameter 2 is not of type 'WebGLContextEventInit'.");
            }
            EventObject* const made = internals.new_event("WebGLContextEvent", *type, bubbles, cancelable);
            made->message = std::move(status);
            return js::Value::object(made);
        }),
        1);
    define_getter(in, *event, "statusMessage", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const self = object_as<EventObject>(this_value);
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        return internals_of(interp).string(self->message);
    });
    static_cast<void>(illegal_constructor);
}

void put_constants(Realm::Internals& in, js::Object& prototype, js::Object* constructor, bool webgl2)
{
    js::Interpreter& interp = in.interpreter;
    auto const put = [&](char const* name, double value) {
        js::define_value(interp, prototype, name, js::Value::number(value), js::Enumerable);
        if (constructor)
            js::define_value(interp, *constructor, name, js::Value::number(value), js::Enumerable);
    };
#define SASHFOLD_PUT_CONSTANT(name, value) put(#name, static_cast<double>(static_cast<std::uint32_t>(value)));
    SASHFOLD_WEBGL1_CONSTANTS(SASHFOLD_PUT_CONSTANT)
    if (webgl2) {
        SASHFOLD_WEBGL2_CONSTANTS(SASHFOLD_PUT_CONSTANT)
        put("TIMEOUT_IGNORED", -1);
    }
#undef SASHFOLD_PUT_CONSTANT
}

js::Object* constructor_of(Realm::Internals& in, std::string_view name)
{
    js::PropertyRef const own = in.interpreter.global()->peek_own(in.interpreter.key(name));
    return own != nullptr && !own->accessor && own->value.is_object() ? own->value.as_object() : nullptr;
}

std::optional<bool> read_flag(js::Interpreter& interp, js::Object& options, char const* name, bool fallback)
{
    std::optional<js::Value> const got = interp.get(options, interp.key(name));
    if (!got)
        return std::nullopt;
    return got->is_undefined() ? fallback : js::Interpreter::to_boolean(*got);
}

}

}

using namespace webgl;

void install_webgl(Realm::Internals& in)
{
    install_object_interfaces(in);
    js::Object* const one = define_interface(in, "WebGLRenderingContext", nullptr);
    put_constants(in, *one, constructor_of(in, "WebGLRenderingContext"), false);
    install_context_members(in, *one);
    install_webgl1_calls(in, *one, false);
    js::Object* const two = define_interface(in, "WebGL2RenderingContext", nullptr);
    put_constants(in, *two, constructor_of(in, "WebGL2RenderingContext"), true);
    install_context_members(in, *two);
    install_webgl1_calls(in, *two, true);
    install_webgl2_calls(in, *two);
    install_extension_interfaces(in);
}

bool is_webgl_context_id(std::string_view id)
{
    return id == "webgl" || id == "experimental-webgl" || id == "webgl2";
}

Native webgl_context_for(Realm::Internals& in, dom::Element& canvas, js::Object*& context, std::string_view id, js::Value const& options)
{
    js::Interpreter& interp = in.interpreter;
    int const version = id == "webgl2" ? 2 : 1;
    if (context) {
        auto* const have = object_as<ContextObject>(js::Value::object(context));
        return have && have->version == version ? js::Value::object(have) : js::Value::null();
    }
    gl::ContextAttributes asked;
    if (options.is_object()) {
        js::Object& given = *options.as_object();
        // The dictionary's members, read in the order WebIDL has them.
        std::optional<bool> const alpha = read_flag(interp, given, "alpha", true);
        std::optional<bool> const antialias = alpha ? read_flag(interp, given, "antialias", true) : std::nullopt;
        std::optional<bool> const depth = antialias ? read_flag(interp, given, "depth", true) : std::nullopt;
        std::optional<bool> const desynchronized = depth ? read_flag(interp, given, "desynchronized", false) : std::nullopt;
        std::optional<bool> const caveat = desynchronized ? read_flag(interp, given, "failIfMajorPerformanceCaveat", false) : std::nullopt;
        if (!caveat)
            return std::nullopt;
        std::optional<js::Value> const preference = interp.get(given, interp.key("powerPreference"));
        if (!preference)
            return std::nullopt;
        if (!preference->is_undefined()) {
            std::optional<std::string> const text = in.to_utf8(*preference);
            if (!text)
                return std::nullopt;
            if (*text != "default" && *text != "low-power" && *text != "high-performance")
                return interp.throw_type_error("Failed to execute 'getContext' on 'HTMLCanvasElement': The provided value '" + *text
                    + "' is not a valid enum value of type WebGLPowerPreference.");
            asked.power_preference = *text;
        }
        std::optional<bool> const premultiplied = read_flag(interp, given, "premultipliedAlpha", true);
        std::optional<bool> const preserve = premultiplied ? read_flag(interp, given, "preserveDrawingBuffer", false) : std::nullopt;
        std::optional<bool> const stencil = preserve ? read_flag(interp, given, "stencil", false) : std::nullopt;
        if (!stencil)
            return std::nullopt;
        asked.alpha = *alpha;
        asked.antialias = *antialias;
        asked.depth = *depth;
        asked.desynchronized = *desynchronized;
        asked.fail_if_major_performance_caveat = *caveat;
        asked.premultiplied_alpha = *premultiplied;
        asked.preserve_drawing_buffer = *preserve;
        asked.stencil = *stencil;
    }
    NodeWrapper& wrapper = wrapper_for(in, canvas);
    ContextObject* made = nullptr;
    {
        js::Heap::NoCollect const no_collect(interp.heap());
        made = interp.heap().allocate<ContextObject>(in.prototype(version == 2 ? "WebGL2RenderingContext" : "WebGLRenderingContext"), wrapper, version);
    }
    js::Interpreter::Roots const roots(interp);
    interp.root(js::Value::object(made));
    made->asked = asked;
    std::pair<int, int> const size = canvas_size_of(canvas);
    std::string error;
    if (!make_gl(*made, size.first, size.second, error)) {
        // The canvas stays without a context, free to be asked again.
        bool prevented = false;
        fire(in, *made, "webglcontextcreationerror", error, prevented);
        return js::Value::null();
    }
    // One context too many on this page's thread: the oldest is lost.
    std::vector<ContextObject*>& live = live_contexts();
    if (live.size() >= most_contexts) {
        ContextObject* const oldest = live.front();
        in.console("warning", "WebGL: too many contexts: the oldest was lost.");
        lose_context(in, *oldest, false);
    }
    live.push_back(made);
    context = made;
    return js::Value::object(made);
}

std::pair<int, int> webgl_buffer_size(js::Object& context)
{
    auto* const self = object_as<ContextObject>(js::Value::object(&context));
    if (!self || !self->context)
        return { 0, 0 };
    return { self->context->drawing_buffer_width(), self->context->drawing_buffer_height() };
}

bool webgl_changed(js::Object& context)
{
    auto* const self = object_as<ContextObject>(js::Value::object(&context));
    return self && self->context && self->context->changes() != self->presented_change;
}

bool webgl_premultiplied(js::Object& context)
{
    auto* const self = object_as<ContextObject>(js::Value::object(&context));
    return !self || !self->context || self->context->attributes().premultiplied_alpha || !self->context->attributes().alpha;
}

bool webgl_drawn(js::Object& context)
{
    auto* const self = object_as<ContextObject>(js::Value::object(&context));
    return self && self->context && self->context->drawn_since_presented();
}

bool webgl_present(Realm::Internals& in, js::Object& context, std::uint8_t* rgba, bool premultiply)
{
    auto* const self = object_as<ContextObject>(js::Value::object(&context));
    if (!self || !self->context)
        return false;
    bool const read = self->context->read_drawing_buffer(rgba, premultiply);
    self->presented_change = self->context->changes();
    after_call(in, *self);
    return read;
}

void webgl_shown(Realm::Internals& in, js::Object& context)
{
    auto* const self = object_as<ContextObject>(js::Value::object(&context));
    if (!self || !self->context)
        return;
    self->context->presented();
    after_call(in, *self);
}

void webgl_canvas_resized(Realm::Internals& in, js::Object& context, int width, int height)
{
    auto* const self = object_as<ContextObject>(js::Value::object(&context));
    if (!self || !self->context)
        return;
    self->context->resize(width, height);
    after_call(in, *self);
}

}
