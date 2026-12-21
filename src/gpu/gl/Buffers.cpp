#include "gpu/gl/Context.h"

#include "gpu/gl/Internal.h"

#include <algorithm>
#include <cstring>

// Buffers and the vertex arrays that read them: a buffer's bytes are kept
// here, checked against by every draw, and copied to the device when a
// draw first needs them.

namespace sashfold::gpu::gl {

using namespace vk;

namespace {

// The largest buffer a page is given.
constexpr std::int64_t largest_buffer = std::int64_t { 1 } << 30;

bool is_usage(GLenum usage, bool webgl2)
{
    switch (usage) {
    case GL_STREAM_DRAW:
    case GL_STATIC_DRAW:
    case GL_DYNAMIC_DRAW:
        return true;
    case GL_STREAM_READ:
    case GL_STREAM_COPY:
    case GL_STATIC_READ:
    case GL_STATIC_COPY:
    case GL_DYNAMIC_READ:
    case GL_DYNAMIC_COPY:
        return webgl2;
    default:
        return false;
    }
}

int type_bytes(GLenum type)
{
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:
        return 1;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
    case GL_HALF_FLOAT:
        return 2;
    case GL_INT:
    case GL_UNSIGNED_INT:
    case GL_FLOAT:
    case GL_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_2_10_10_10_REV:
        return 4;
    default:
        return 0;
    }
}

}

std::shared_ptr<Buffer> Context::create_buffer()
{
    auto buffer = std::make_shared<Buffer>();
    buffer->context = m_id;
    return buffer;
}

std::shared_ptr<VertexArray> Context::create_vertex_array()
{
    auto array = std::make_shared<VertexArray>();
    array->context = m_id;
    return array;
}

std::shared_ptr<Buffer>* Context::buffer_slot(GLenum target)
{
    switch (target) {
    case GL_ARRAY_BUFFER:
        return &m_array_buffer;
    case GL_ELEMENT_ARRAY_BUFFER:
        return &m_vertex_array->elements;
    default:
        break;
    }
    if (!webgl2())
        return nullptr;
    switch (target) {
    case GL_COPY_READ_BUFFER:
        return &m_copy_read_buffer;
    case GL_COPY_WRITE_BUFFER:
        return &m_copy_write_buffer;
    case GL_PIXEL_PACK_BUFFER:
        return &m_pack_buffer;
    case GL_PIXEL_UNPACK_BUFFER:
        return &m_unpack_buffer;
    case GL_TRANSFORM_FEEDBACK_BUFFER:
        return &m_feedback->generic;
    case GL_UNIFORM_BUFFER:
        return &m_uniform_buffer;
    default:
        return nullptr;
    }
}

std::shared_ptr<Buffer> const& Context::bound_buffer(GLenum target)
{
    static std::shared_ptr<Buffer> const none;
    std::shared_ptr<Buffer>* const slot = buffer_slot(target);
    return slot ? *slot : none;
}

Buffer* Context::buffer_at(GLenum target, char const* function)
{
    std::shared_ptr<Buffer>* const slot = buffer_slot(target);
    if (!slot) {
        error(GL_INVALID_ENUM, std::string(function) + ": not a buffer target");
        return nullptr;
    }
    if (!*slot) {
        error(GL_INVALID_OPERATION, std::string(function) + ": no buffer is bound");
        return nullptr;
    }
    return slot->get();
}

bool Context::bound_for_feedback(Buffer const& buffer) const
{
    if (!m_feedback)
        return false;
    if (m_feedback->generic.get() == &buffer)
        return true;
    return std::any_of(m_feedback->buffers.begin(), m_feedback->buffers.end(), [&](IndexedBuffer const& one) { return one.buffer.get() == &buffer; });
}

bool Context::bound_elsewhere(Buffer const& buffer) const
{
    std::shared_ptr<Buffer> const* const slots[] = { &m_array_buffer, &m_vertex_array->elements, &m_copy_read_buffer, &m_copy_write_buffer,
        &m_pack_buffer, &m_unpack_buffer, &m_uniform_buffer };
    for (std::shared_ptr<Buffer> const* slot : slots) {
        if (slot->get() == &buffer)
            return true;
    }
    if (std::any_of(m_uniform_buffers.begin(), m_uniform_buffers.end(), [&](IndexedBuffer const& one) { return one.buffer.get() == &buffer; }))
        return true;
    return std::any_of(m_vertex_array->attributes.begin(), m_vertex_array->attributes.end(),
        [&](VertexAttribute const& attribute) { return attribute.buffer.get() == &buffer; });
}

bool Context::bind_allowed(GLenum target, Buffer& buffer, char const* function)
{
    bool const indices = target == GL_ELEMENT_ARRAY_BUFFER;
    bool const either = target == GL_COPY_READ_BUFFER || target == GL_COPY_WRITE_BUFFER;
    if (buffer.bound_once && !either && buffer.holds_indices != indices) {
        error(GL_INVALID_OPERATION, std::string(function) + ": a buffer of indices and a buffer of other data are never each other");
        return false;
    }
    if (webgl2()) {
        // A buffer transform feedback writes is bound nowhere else meanwhile.
        if (target == GL_TRANSFORM_FEEDBACK_BUFFER ? bound_elsewhere(buffer) : bound_for_feedback(buffer)) {
            error(GL_INVALID_OPERATION, std::string(function) + ": the buffer is bound for transform feedback and for something else");
            return false;
        }
    }
    if (!either && !buffer.bound_once) {
        buffer.bound_once = true;
        buffer.holds_indices = indices;
    }
    return true;
}

void Context::bind_buffer(GLenum target, std::shared_ptr<Buffer> buffer)
{
    std::shared_ptr<Buffer>* const slot = buffer_slot(target);
    if (!slot)
        return error(GL_INVALID_ENUM, "bindBuffer: not a buffer target");
    if (!usable(buffer.get(), true, "bindBuffer"))
        return;
    if (buffer) {
        // Bound where it is already: nothing to refuse.
        std::shared_ptr<Buffer> const before = std::exchange(*slot, nullptr);
        if (!bind_allowed(target, *buffer, "bindBuffer")) {
            *slot = before;
            return;
        }
    }
    *slot = std::move(buffer);
}

void Context::bind_buffer_base(GLenum target, std::uint32_t index, std::shared_ptr<Buffer> buffer)
{
    bind_buffer_range(target, index, std::move(buffer), 0, 0);
}

void Context::bind_buffer_range(GLenum target, std::uint32_t index, std::shared_ptr<Buffer> buffer, std::int64_t offset, std::int64_t size)
{
    if (target != GL_TRANSFORM_FEEDBACK_BUFFER && target != GL_UNIFORM_BUFFER)
        return error(GL_INVALID_ENUM, "bindBufferRange: not an indexed buffer target");
    bool const feedback = target == GL_TRANSFORM_FEEDBACK_BUFFER;
    std::size_t const count = feedback ? m_feedback->buffers.size() : static_cast<std::size_t>(m_limits.max_uniform_buffer_bindings);
    if (index >= count)
        return error(GL_INVALID_VALUE, "bindBufferRange: no such binding point");
    if (!usable(buffer.get(), true, "bindBufferRange"))
        return;
    if (buffer && (offset < 0 || size < 0))
        return error(GL_INVALID_VALUE, "bindBufferRange: a negative offset or size");
    if (feedback && m_feedback->active)
        return error(GL_INVALID_OPERATION, "bindBufferRange: transform feedback is active");
    if (buffer && feedback && ((offset & 3) != 0 || (size & 3) != 0))
        return error(GL_INVALID_VALUE, "bindBufferRange: a transform feedback range is a multiple of four bytes");
    if (buffer && !feedback && offset % m_limits.uniform_buffer_offset_alignment != 0)
        return error(GL_INVALID_VALUE, "bindBufferRange: the offset is not a multiple of UNIFORM_BUFFER_OFFSET_ALIGNMENT");
    IndexedBuffer& point = feedback ? m_feedback->buffers[index] : m_uniform_buffers[index];
    std::shared_ptr<Buffer>& generic = feedback ? m_feedback->generic : m_uniform_buffer;
    if (buffer) {
        std::shared_ptr<Buffer> const before_point = std::exchange(point.buffer, nullptr);
        std::shared_ptr<Buffer> const before_generic = std::exchange(generic, nullptr);
        bool const allowed = bind_allowed(target, *buffer, "bindBufferRange");
        point.buffer = before_point;
        generic = before_generic;
        if (!allowed)
            return;
    }
    point.buffer = buffer;
    point.offset = buffer ? offset : 0;
    point.size = buffer ? size : 0;
    generic = std::move(buffer);
}

void Context::buffer_changed(Buffer& buffer, std::size_t from, std::size_t to)
{
    buffer.ranges.clear();
    if (buffer.stale_from == buffer.stale_to) {
        buffer.stale_from = from;
        buffer.stale_to = to;
    } else {
        buffer.stale_from = std::min(buffer.stale_from, from);
        buffer.stale_to = std::max(buffer.stale_to, to);
    }
}

void Context::buffer_data(GLenum target, std::int64_t size, std::uint8_t const* data, GLenum usage)
{
    if (!buffer_slot(target))
        return error(GL_INVALID_ENUM, "bufferData: not a buffer target");
    if (!is_usage(usage, webgl2()))
        return error(GL_INVALID_ENUM, "bufferData: not a usage");
    Buffer* const buffer = buffer_at(target, "bufferData");
    if (!buffer)
        return;
    if (size < 0)
        return error(GL_INVALID_VALUE, "bufferData: a negative size");
    if (size > largest_buffer)
        return error(GL_OUT_OF_MEMORY, "bufferData: larger than a buffer may be");
    if (target == GL_TRANSFORM_FEEDBACK_BUFFER && m_feedback->active)
        return error(GL_INVALID_OPERATION, "bufferData: transform feedback is writing the buffer");
    auto const bytes = static_cast<std::size_t>(size);
    // A new store: the device's copy is made again when a draw needs it,
    // and what was drawn from the old one keeps it. Counted twice: the
    // bytes here and the device's copy.
    buffer->gpu.reset();
    buffer->gpu_newer = false;
    buffer->ranges.clear();
    *m_charge -= std::min(*m_charge, buffer->charged);
    buffer->charged = 0;
    if (!charge(static_cast<std::uint64_t>(bytes) * 2)) {
        buffer->data.clear();
        return;
    }
    buffer->charged_to = m_charge;
    buffer->charged = bytes;
    *m_charge += bytes;
    std::vector<std::uint8_t> fresh;
    try {
        if (data)
            fresh.assign(data, data + bytes);
        else
            fresh.assign(bytes, 0);
    } catch (std::bad_alloc const&) {
        return error(GL_OUT_OF_MEMORY, "bufferData: no memory");
    }
    buffer->data = std::move(fresh);
    buffer->usage = usage;
    buffer->stale_from = 0;
    buffer->stale_to = bytes;
}

void Context::buffer_sub_data(GLenum target, std::int64_t offset, std::uint8_t const* data, std::size_t size)
{
    Buffer* const buffer = buffer_at(target, "bufferSubData");
    if (!buffer)
        return;
    if (offset < 0)
        return error(GL_INVALID_VALUE, "bufferSubData: a negative offset");
    if (static_cast<std::uint64_t>(offset) + size > buffer->data.size())
        return error(GL_INVALID_VALUE, "bufferSubData: the data reaches past the buffer's end");
    if (target == GL_TRANSFORM_FEEDBACK_BUFFER && m_feedback->active)
        return error(GL_INVALID_OPERATION, "bufferSubData: transform feedback is writing the buffer");
    if (size == 0)
        return;
    read_back(*buffer);
    std::memcpy(buffer->data.data() + offset, data, size);
    buffer_changed(*buffer, static_cast<std::size_t>(offset), static_cast<std::size_t>(offset) + size);
}

void Context::copy_buffer_sub_data(GLenum read_target, GLenum write_target, std::int64_t read_offset, std::int64_t write_offset, std::int64_t size)
{
    if (!buffer_slot(read_target) || !buffer_slot(write_target))
        return error(GL_INVALID_ENUM, "copyBufferSubData: not a buffer target");
    Buffer* const from = buffer_at(read_target, "copyBufferSubData");
    Buffer* const to = from ? buffer_at(write_target, "copyBufferSubData") : nullptr;
    if (!from || !to)
        return;
    if (read_offset < 0 || write_offset < 0 || size < 0)
        return error(GL_INVALID_VALUE, "copyBufferSubData: a negative offset or size");
    if (static_cast<std::uint64_t>(read_offset) + static_cast<std::uint64_t>(size) > from->data.size()
        || static_cast<std::uint64_t>(write_offset) + static_cast<std::uint64_t>(size) > to->data.size())
        return error(GL_INVALID_VALUE, "copyBufferSubData: the range reaches past a buffer's end");
    if (from == to && read_offset < write_offset + size && write_offset < read_offset + size)
        return error(GL_INVALID_VALUE, "copyBufferSubData: the ranges overlap");
    if (from->bound_once && to->bound_once && from->holds_indices != to->holds_indices)
        return error(GL_INVALID_OPERATION, "copyBufferSubData: indices and other data are not copied into each other");
    if ((bound_for_feedback(*from) || bound_for_feedback(*to)) && m_feedback->active)
        return error(GL_INVALID_OPERATION, "copyBufferSubData: transform feedback is writing a buffer");
    if (size == 0)
        return;
    read_back(*from);
    read_back(*to);
    std::memmove(to->data.data() + write_offset, from->data.data() + read_offset, static_cast<std::size_t>(size));
    buffer_changed(*to, static_cast<std::size_t>(write_offset), static_cast<std::size_t>(write_offset + size));
}

void Context::get_buffer_sub_data(GLenum target, std::int64_t offset, std::uint8_t* out, std::size_t size)
{
    Buffer* const buffer = buffer_at(target, "getBufferSubData");
    if (!buffer)
        return;
    if (offset < 0)
        return error(GL_INVALID_VALUE, "getBufferSubData: a negative offset");
    if (static_cast<std::uint64_t>(offset) + size > buffer->data.size())
        return error(GL_INVALID_VALUE, "getBufferSubData: the range reaches past the buffer's end");
    if (bound_for_feedback(*buffer) && m_feedback->active)
        return error(GL_INVALID_OPERATION, "getBufferSubData: transform feedback is writing the buffer");
    read_back(*buffer);
    if (size != 0)
        std::memcpy(out, buffer->data.data() + offset, size);
}

Param Context::get_buffer_parameter(GLenum target, GLenum name)
{
    if (!buffer_slot(target)) {
        error(GL_INVALID_ENUM, "getBufferParameter: not a buffer target");
        return Param::null();
    }
    if (name != GL_BUFFER_SIZE && name != GL_BUFFER_USAGE) {
        error(GL_INVALID_ENUM, "getBufferParameter: not a buffer parameter");
        return Param::null();
    }
    Buffer* const buffer = buffer_at(target, "getBufferParameter");
    if (!buffer)
        return Param::null();
    if (name == GL_BUFFER_SIZE)
        return Param::of_int(static_cast<std::int64_t>(buffer->data.size()));
    return Param::of_uint(buffer->usage);
}

bool Context::sync_buffer(Buffer& buffer)
{
    constexpr VkFlags usage = buffer_usage_vertex_buffer | buffer_usage_index_buffer | buffer_usage_uniform_buffer | buffer_usage_transfer_src
        | buffer_usage_transfer_dst;
    std::size_t const size = buffer.data.size();
    bool const in_use = buffer.gpu && buffer.gpu->kept == m_epoch;
    bool const stale = buffer.stale_from != buffer.stale_to;
    if (!buffer.gpu || (stale && in_use)) {
        // A copy commands already recorded read stays as they saw it: the
        // new bytes go into a copy of their own.
        std::shared_ptr<GpuBuffer> made
            = GpuBuffer::make(m_gpu, size, usage | (m_gpu->features().transform_feedback ? buffer_usage_transform_feedback_buffer : 0));
        if (!made) {
            error(GL_OUT_OF_MEMORY, "the device has no memory for a buffer");
            return false;
        }
        made->charged_to = m_charge;
        made->charged = size;
        *m_charge += made->charged;
        if (buffer.gpu_newer && buffer.gpu)
            read_back(buffer);
        if (size != 0)
            std::memcpy(made->mapped, buffer.data.data(), size);
        buffer.gpu = std::move(made);
    } else if (stale) {
        std::size_t const to = std::min(buffer.stale_to, size);
        if (buffer.stale_from < to)
            std::memcpy(buffer.gpu->mapped + buffer.stale_from, buffer.data.data() + buffer.stale_from, to - buffer.stale_from);
    }
    buffer.stale_from = buffer.stale_to = 0;
    return true;
}

void Context::read_back(Buffer& buffer)
{
    if (!buffer.gpu_newer || !buffer.gpu)
        return;
    // What wrote it may still be recorded only.
    submit();
    std::memcpy(buffer.data.data(), buffer.gpu->mapped, std::min<std::size_t>(buffer.data.size(), buffer.gpu->size));
    buffer.gpu_newer = false;
    buffer.ranges.clear();
}

void Context::delete_buffer(std::shared_ptr<Buffer> const& buffer)
{
    if (!buffer || buffer->context != m_id || buffer->deleted)
        return;
    buffer->deleted = true;
    for (std::shared_ptr<Buffer>* slot :
        { &m_array_buffer, &m_vertex_array->elements, &m_copy_read_buffer, &m_copy_write_buffer, &m_pack_buffer, &m_unpack_buffer, &m_uniform_buffer }) {
        if (*slot == buffer)
            slot->reset();
    }
    for (IndexedBuffer& point : m_uniform_buffers) {
        if (point.buffer == buffer)
            point = IndexedBuffer {};
    }
    if (m_feedback) {
        if (m_feedback->generic == buffer)
            m_feedback->generic.reset();
        for (IndexedBuffer& point : m_feedback->buffers) {
            if (point.buffer == buffer)
                point = IndexedBuffer {};
        }
    }
    // The vertex array that is bound lets it go; another keeps it until
    // its pointers are set again.
    for (VertexAttribute& attribute : m_vertex_array->attributes) {
        if (attribute.buffer == buffer)
            attribute.buffer.reset();
    }
}

bool Context::index_range(Buffer& buffer, GLenum type, std::uint64_t offset, std::uint32_t count, IndexRange& out)
{
    read_back(buffer);
    for (IndexRange const& known : buffer.ranges) {
        if (known.type == type && known.offset == offset && known.count == count) {
            out = known;
            return true;
        }
    }
    std::size_t const width = type == GL_UNSIGNED_BYTE ? 1 : type == GL_UNSIGNED_SHORT ? 2 : 4;
    if (offset + static_cast<std::uint64_t>(count) * width > buffer.data.size())
        return false;
    IndexRange range;
    range.type = type;
    range.offset = offset;
    range.count = count;
    // In WebGL 2 the greatest value of the type restarts a strip, and is
    // no vertex's number.
    std::uint32_t const restart = !webgl2() ? 0 : width == 1 ? 0xffu : width == 2 ? 0xffffu : 0xffffffffu;
    std::uint8_t const* at = buffer.data.data() + offset;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t value = 0;
        if (width == 1) {
            value = at[i];
        } else if (width == 2) {
            std::uint16_t two = 0;
            std::memcpy(&two, at + i * 2u, 2);
            value = two;
        } else {
            std::memcpy(&value, at + static_cast<std::size_t>(i) * 4u, 4);
        }
        if (webgl2() && value == restart) {
            range.restart = true;
            continue;
        }
        range.any = true;
        range.greatest = std::max(range.greatest, value);
    }
    if (buffer.ranges.size() >= 16)
        buffer.ranges.erase(buffer.ranges.begin());
    buffer.ranges.push_back(range);
    out = range;
    return true;
}

// --- Vertex arrays --------------------------------------------------------------------

void Context::bind_vertex_array(std::shared_ptr<VertexArray> array)
{
    if (!usable(array.get(), true, "bindVertexArray"))
        return;
    if (array)
        array->bound_once = true;
    m_vertex_array = array ? std::move(array) : m_default_vertex_array;
}

void Context::delete_vertex_array(std::shared_ptr<VertexArray> const& array)
{
    if (!array || array->context != m_id || array->deleted)
        return;
    array->deleted = true;
    if (m_vertex_array == array)
        m_vertex_array = m_default_vertex_array;
}

void Context::enable_vertex_attrib_array(std::uint32_t index, bool on)
{
    if (index >= static_cast<std::uint32_t>(m_limits.max_vertex_attribs))
        return error(GL_INVALID_VALUE, "enableVertexAttribArray: no such attribute");
    m_vertex_array->attributes[index].enabled = on;
}

void Context::vertex_attrib_pointer(std::uint32_t index, int size, GLenum type, bool normalized, int stride, std::int64_t offset, bool integer)
{
    char const* const function = integer ? "vertexAttribIPointer" : "vertexAttribPointer";
    auto const refuse = [&](GLenum code, char const* why) { error(code, std::string(function) + ": " + why); };
    bool known = false;
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
        known = true;
        break;
    case GL_FLOAT:
        known = !integer;
        break;
    case GL_INT:
    case GL_UNSIGNED_INT:
        known = webgl2();
        break;
    case GL_HALF_FLOAT:
    case GL_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_2_10_10_10_REV:
        known = webgl2() && !integer;
        break;
    default:
        break;
    }
    if (!known)
        return refuse(GL_INVALID_ENUM, "not a type an attribute can have");
    if (index >= static_cast<std::uint32_t>(m_limits.max_vertex_attribs))
        return refuse(GL_INVALID_VALUE, "no such attribute");
    if (size < 1 || size > 4)
        return refuse(GL_INVALID_VALUE, "an attribute has one to four components");
    if ((type == GL_INT_2_10_10_10_REV || type == GL_UNSIGNED_INT_2_10_10_10_REV) && size != 4)
        return refuse(GL_INVALID_OPERATION, "a packed type has four components");
    if (stride < 0 || stride > 255)
        return refuse(GL_INVALID_VALUE, "the stride is 0 to 255");
    if (offset < 0)
        return refuse(GL_INVALID_VALUE, "a negative offset");
    int const width = type_bytes(type);
    if (stride % width != 0 || offset % width != 0)
        return refuse(GL_INVALID_OPERATION, "the stride and offset are multiples of the type's size");
    if (!m_array_buffer && offset != 0)
        return refuse(GL_INVALID_OPERATION, "no buffer is bound to ARRAY_BUFFER");
    VertexAttribute& attribute = m_vertex_array->attributes[index];
    attribute.size = size;
    attribute.type = type;
    attribute.normalized = normalized && !integer;
    attribute.integer = integer;
    attribute.stride = stride;
    attribute.offset = offset;
    attribute.buffer = m_array_buffer;
}

void Context::vertex_attrib_divisor(std::uint32_t index, std::uint32_t divisor)
{
    if (index >= static_cast<std::uint32_t>(m_limits.max_vertex_attribs))
        return error(GL_INVALID_VALUE, "vertexAttribDivisor: no such attribute");
    m_vertex_array->attributes[index].divisor = divisor;
}

void Context::vertex_attrib(std::uint32_t index, int kind, std::array<std::uint32_t, 4> bits)
{
    if (index >= static_cast<std::uint32_t>(m_limits.max_vertex_attribs))
        return error(GL_INVALID_VALUE, "vertexAttrib: no such attribute");
    m_attribute_values[index] = bits;
    m_attribute_kinds[index] = static_cast<std::uint8_t>(kind);
}

Param Context::get_vertex_attrib(std::uint32_t index, GLenum name)
{
    if (index >= static_cast<std::uint32_t>(m_limits.max_vertex_attribs)) {
        error(GL_INVALID_VALUE, "getVertexAttrib: no such attribute");
        return Param::null();
    }
    VertexAttribute const& attribute = m_vertex_array->attributes[index];
    switch (name) {
    case GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING:
        return Param::of_object(attribute.buffer);
    case GL_VERTEX_ATTRIB_ARRAY_ENABLED:
        return Param::of_bool(attribute.enabled);
    case GL_VERTEX_ATTRIB_ARRAY_SIZE:
        return Param::of_int(attribute.size);
    case GL_VERTEX_ATTRIB_ARRAY_STRIDE:
        return Param::of_int(attribute.stride);
    case GL_VERTEX_ATTRIB_ARRAY_TYPE:
        return Param::of_uint(attribute.type);
    case GL_VERTEX_ATTRIB_ARRAY_NORMALIZED:
        return Param::of_bool(attribute.normalized);
    case GL_CURRENT_VERTEX_ATTRIB: {
        std::array<std::uint32_t, 4> const& bits = m_attribute_values[index];
        std::vector<double> values(4);
        for (std::size_t i = 0; i < 4; ++i) {
            if (m_attribute_kinds[index] == 0) {
                float value = 0;
                std::memcpy(&value, &bits[i], 4);
                values[i] = static_cast<double>(value);
            } else if (m_attribute_kinds[index] == 1) {
                values[i] = static_cast<std::int32_t>(bits[i]);
            } else {
                values[i] = bits[i];
            }
        }
        if (m_attribute_kinds[index] == 1)
            return Param::of_ints(std::move(values));
        if (m_attribute_kinds[index] == 2)
            return Param::of_uints(std::move(values));
        return Param::of_floats(std::move(values));
    }
    case GL_VERTEX_ATTRIB_ARRAY_DIVISOR:
        if (webgl2() || enabled(Extension::AngleInstancedArrays))
            return Param::of_int(attribute.divisor);
        break;
    case GL_VERTEX_ATTRIB_ARRAY_INTEGER:
        if (webgl2())
            return Param::of_bool(attribute.integer);
        break;
    default:
        break;
    }
    error(GL_INVALID_ENUM, "getVertexAttrib: not an attribute parameter");
    return Param::null();
}

std::int64_t Context::get_vertex_attrib_offset(std::uint32_t index, GLenum name)
{
    if (name != GL_VERTEX_ATTRIB_ARRAY_POINTER) {
        error(GL_INVALID_ENUM, "getVertexAttribOffset: not VERTEX_ATTRIB_ARRAY_POINTER");
        return 0;
    }
    if (index >= static_cast<std::uint32_t>(m_limits.max_vertex_attribs)) {
        error(GL_INVALID_VALUE, "getVertexAttribOffset: no such attribute");
        return 0;
    }
    return m_vertex_array->attributes[index].offset;
}

}
