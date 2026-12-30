#include "gpu/Shaders.h"

#include "gpu/Spirv.h"

namespace sashfold::gpu {

namespace {

using namespace spirv;

// The push-constant block both stages declare: three vec4s.
struct Constants {
    Id vec4 = 0;
    Id variable = 0;
    Id member_pointer = 0;
};

Constants declare_constants(Module& m)
{
    Constants c;
    c.vec4 = m.type_vector(m.type_float(), 4);
    Id const block = m.type_struct({ c.vec4, c.vec4, c.vec4 });
    m.decorate(block, Decoration::Block);
    m.decorate_member(block, 0, Decoration::Offset, { 0 });
    m.decorate_member(block, 1, Decoration::Offset, { 16 });
    m.decorate_member(block, 2, Decoration::Offset, { 32 });
    c.variable = m.variable(StorageClass::PushConstant, block);
    c.member_pointer = m.type_pointer(StorageClass::PushConstant, c.vec4);
    return c;
}

Id load_member(Module& m, Constants const& c, std::int32_t member)
{
    Id const pointer = m.emit(Op::AccessChain, c.member_pointer, { c.variable, m.constant_int(member) });
    return m.load(c.vec4, pointer);
}

}

// gl_Position = vec4(mix(dest.xy, dest.zw, corner), 0, 1) and the same of
// `source` for the picture's coordinate, where corner is (index & 1,
// index >> 1 & 1): a strip of four vertices is the rectangle.
std::vector<std::uint32_t> quad_vertex_shader()
{
    Module m;
    Id const float_type = m.type_float();
    Id const int_type = m.type_int(true);
    Id const vec2 = m.type_vector(float_type, 2);
    Constants const constants = declare_constants(m);
    Id const vertex_index = m.variable(StorageClass::Input, int_type);
    m.decorate(vertex_index, Decoration::BuiltIn, { static_cast<std::uint32_t>(BuiltIn::VertexIndex) });
    Id const position = m.variable(StorageClass::Output, constants.vec4);
    m.decorate(position, Decoration::BuiltIn, { static_cast<std::uint32_t>(BuiltIn::Position) });
    Id const coordinate = m.variable(StorageClass::Output, vec2);
    m.decorate(coordinate, Decoration::Location, { 0 });

    Id const one = m.constant_int(1);
    Id const main = m.begin_function(m.type_void());
    Id const index = m.load(int_type, vertex_index);
    Id const across = m.emit(Op::BitwiseAnd, int_type, { index, one });
    Id const down = m.emit(Op::BitwiseAnd, int_type, { m.emit(Op::ShiftRightArithmetic, int_type, { index, one }), one });
    Id const corner = m.emit(Op::CompositeConstruct, vec2,
        { m.emit(Op::ConvertSToF, float_type, { across }), m.emit(Op::ConvertSToF, float_type, { down }) });
    auto const between = [&](std::int32_t member) {
        Id const box = load_member(m, constants, member);
        Id const first = m.emit(Op::VectorShuffle, vec2, { box, box, 0, 1 });
        Id const second = m.emit(Op::VectorShuffle, vec2, { box, box, 2, 3 });
        return m.glsl(Glsl::FMix, vec2, { first, second, corner });
    };
    Id const placed = between(0);
    m.store(position, m.emit(Op::CompositeConstruct, constants.vec4,
        { m.emit(Op::CompositeExtract, float_type, { placed, 0 }), m.emit(Op::CompositeExtract, float_type, { placed, 1 }),
            m.constant_float(0), m.constant_float(1) }));
    m.store(coordinate, between(1));
    m.end_function();
    m.entry_point(ExecutionModel::Vertex, main, "main", { vertex_index, position, coordinate });
    return m.words();
}

std::vector<std::uint32_t> picture_fragment_shader()
{
    Module m;
    Id const vec2 = m.type_vector(m.type_float(), 2);
    Constants const constants = declare_constants(m);
    Id const coordinate = m.variable(StorageClass::Input, vec2);
    m.decorate(coordinate, Decoration::Location, { 0 });
    Id const out = m.variable(StorageClass::Output, constants.vec4);
    m.decorate(out, Decoration::Location, { 0 });
    Id const sampled = m.type_sampled_image(m.type_image_2d());
    Id const picture = m.variable(StorageClass::UniformConstant, sampled);
    m.decorate(picture, Decoration::DescriptorSet, { 0 });
    m.decorate(picture, Decoration::Binding, { 0 });

    Id const main = m.begin_function(m.type_void());
    Id const pixel = m.emit(Op::ImageSampleImplicitLod, constants.vec4, { m.load(sampled, picture), m.load(vec2, coordinate) });
    m.store(out, m.emit(Op::FMul, constants.vec4, { pixel, load_member(m, constants, 2) }));
    m.end_function();
    m.entry_point(ExecutionModel::Fragment, main, "main", { coordinate, out });
    m.origin_upper_left(main);
    return m.words();
}

// out = vec4(dot(row0, s), dot(row1, s), dot(row2, s), 1) where s is
// (luma at the coordinate, the two color differences at the coordinate
// moved right by color.x, 1). Both coordinates are kept inside the picture
// (`within`: left, top, right, bottom; the color differences' a further
// color.yz in from each side), which may be a part of what the planes hold.
// The block is the quad's with the three rows and `within` after it.
std::vector<std::uint32_t> yuv_fragment_shader()
{
    Module m;
    Id const float_type = m.type_float();
    Id const vec2 = m.type_vector(float_type, 2);
    Id const vec4 = m.type_vector(float_type, 4);
    Id const block = m.type_struct({ vec4, vec4, vec4, vec4, vec4, vec4, vec4 });
    m.decorate(block, Decoration::Block);
    for (std::uint32_t member = 0; member < 7; ++member)
        m.decorate_member(block, member, Decoration::Offset, { member * 16 });
    Id const constants = m.variable(StorageClass::PushConstant, block);
    Id const member_pointer = m.type_pointer(StorageClass::PushConstant, vec4);
    auto const member = [&](std::int32_t index) {
        return m.load(vec4, m.emit(Op::AccessChain, member_pointer, { constants, m.constant_int(index) }));
    };
    Id const coordinate = m.variable(StorageClass::Input, vec2);
    m.decorate(coordinate, Decoration::Location, { 0 });
    Id const out = m.variable(StorageClass::Output, vec4);
    m.decorate(out, Decoration::Location, { 0 });
    Id const sampled = m.type_sampled_image(m.type_image_2d());
    Id const luma = m.variable(StorageClass::UniformConstant, sampled);
    m.decorate(luma, Decoration::DescriptorSet, { 0 });
    m.decorate(luma, Decoration::Binding, { 0 });
    Id const chroma = m.variable(StorageClass::UniformConstant, sampled);
    m.decorate(chroma, Decoration::DescriptorSet, { 0 });
    m.decorate(chroma, Decoration::Binding, { 1 });

    Id const main = m.begin_function(m.type_void());
    Id const moved = member(2);
    Id const within = member(6);
    Id const least = m.emit(Op::VectorShuffle, vec2, { within, within, 0, 1 });
    Id const most = m.emit(Op::VectorShuffle, vec2, { within, within, 2, 3 });
    Id const inset = m.emit(Op::VectorShuffle, vec2, { moved, moved, 1, 2 });
    Id const at = m.glsl(Glsl::FClamp, vec2, { m.load(vec2, coordinate), least, most });
    Id const right = m.emit(Op::CompositeConstruct, vec2, { m.emit(Op::CompositeExtract, float_type, { moved, 0 }), m.constant_float(0) });
    Id const chroma_at = m.glsl(Glsl::FClamp, vec2,
        { m.emit(Op::FAdd, vec2, { at, right }), m.emit(Op::FAdd, vec2, { least, inset }), m.emit(Op::FSub, vec2, { most, inset }) });
    Id const y = m.emit(Op::ImageSampleImplicitLod, vec4, { m.load(sampled, luma), at });
    Id const c = m.emit(Op::ImageSampleImplicitLod, vec4, { m.load(sampled, chroma), chroma_at });
    Id const sample = m.emit(Op::CompositeConstruct, vec4,
        { m.emit(Op::CompositeExtract, float_type, { y, 0 }), m.emit(Op::CompositeExtract, float_type, { c, 0 }),
            m.emit(Op::CompositeExtract, float_type, { c, 1 }), m.constant_float(1) });
    Id const red = m.emit(Op::Dot, float_type, { member(3), sample });
    Id const green = m.emit(Op::Dot, float_type, { member(4), sample });
    Id const blue = m.emit(Op::Dot, float_type, { member(5), sample });
    m.store(out, m.emit(Op::CompositeConstruct, vec4, { red, green, blue, m.constant_float(1) }));
    m.end_function();
    m.entry_point(ExecutionModel::Fragment, main, "main", { coordinate, out });
    m.origin_upper_left(main);
    return m.words();
}

namespace {

// The plane's block, which both of its stages declare: six vec4s.
struct PlaneBlock {
    Id vec4 = 0;
    Id variable = 0;
    Id member_pointer = 0;
};

PlaneBlock declare_plane(Module& m)
{
    PlaneBlock block;
    block.vec4 = m.type_vector(m.type_float(), 4);
    Id const type = m.type_struct({ block.vec4, block.vec4, block.vec4, block.vec4, block.vec4, block.vec4 });
    m.decorate(type, Decoration::Block);
    for (std::uint32_t member = 0; member < 6; ++member)
        m.decorate_member(type, member, Decoration::Offset, { member * 16 });
    block.variable = m.variable(StorageClass::PushConstant, type);
    block.member_pointer = m.type_pointer(StorageClass::PushConstant, block.vec4);
    return block;
}

Id plane_member(Module& m, PlaneBlock const& block, std::int32_t member)
{
    return m.load(block.vec4, m.emit(Op::AccessChain, block.member_pointer, { block.variable, m.constant_int(member) }));
}

}

// at = mix(source.xy, source.zw, corner); p = (dot(row0.xyz, (at, 1)), dot(row1.xyz, (at, 1)), dot(row2.xyz, (at, 1)));
// gl_Position = vec4(p.x * scale.x - p.z, p.y * scale.y - p.z, 0, p.z): the frame's pixel p.xy / p.z, with the
// division left to the GPU so that the picture's coordinate is carried across the plane in perspective.
std::vector<std::uint32_t> plane_vertex_shader()
{
    Module m;
    Id const float_type = m.type_float();
    Id const int_type = m.type_int(true);
    Id const vec2 = m.type_vector(float_type, 2);
    Id const vec3 = m.type_vector(float_type, 3);
    PlaneBlock const block = declare_plane(m);
    Id const vertex_index = m.variable(StorageClass::Input, int_type);
    m.decorate(vertex_index, Decoration::BuiltIn, { static_cast<std::uint32_t>(BuiltIn::VertexIndex) });
    Id const position = m.variable(StorageClass::Output, block.vec4);
    m.decorate(position, Decoration::BuiltIn, { static_cast<std::uint32_t>(BuiltIn::Position) });
    Id const coordinate = m.variable(StorageClass::Output, vec2);
    m.decorate(coordinate, Decoration::Location, { 0 });

    Id const one = m.constant_int(1);
    Id const main = m.begin_function(m.type_void());
    Id const index = m.load(int_type, vertex_index);
    Id const across = m.emit(Op::BitwiseAnd, int_type, { index, one });
    Id const down = m.emit(Op::BitwiseAnd, int_type, { m.emit(Op::ShiftRightArithmetic, int_type, { index, one }), one });
    Id const corner = m.emit(Op::CompositeConstruct, vec2,
        { m.emit(Op::ConvertSToF, float_type, { across }), m.emit(Op::ConvertSToF, float_type, { down }) });
    Id const source = plane_member(m, block, 3);
    Id const at = m.glsl(Glsl::FMix, vec2,
        { m.emit(Op::VectorShuffle, vec2, { source, source, 0, 1 }), m.emit(Op::VectorShuffle, vec2, { source, source, 2, 3 }), corner });
    Id const point = m.emit(Op::CompositeConstruct, vec3,
        { m.emit(Op::CompositeExtract, float_type, { at, 0 }), m.emit(Op::CompositeExtract, float_type, { at, 1 }), m.constant_float(1) });
    auto const along = [&](std::int32_t row) {
        Id const whole = plane_member(m, block, row);
        return m.emit(Op::Dot, float_type, { m.emit(Op::VectorShuffle, vec3, { whole, whole, 0, 1, 2 }), point });
    };
    Id const x = along(0);
    Id const y = along(1);
    Id const w = along(2);
    Id const scale = plane_member(m, block, 4);
    Id const clip_x = m.emit(Op::FSub, float_type, { m.emit(Op::FMul, float_type, { x, m.emit(Op::CompositeExtract, float_type, { scale, 0 }) }), w });
    Id const clip_y = m.emit(Op::FSub, float_type, { m.emit(Op::FMul, float_type, { y, m.emit(Op::CompositeExtract, float_type, { scale, 1 }) }), w });
    m.store(position, m.emit(Op::CompositeConstruct, block.vec4, { clip_x, clip_y, m.constant_float(0), w }));
    m.store(coordinate, at);
    m.end_function();
    m.entry_point(ExecutionModel::Vertex, main, "main", { vertex_index, position, coordinate });
    return m.words();
}

// t = clamp(coordinate, show.yy, show.zw) - 0.5; the four pixels around it are at floor(t) + 0.5 and one further each way, weighted by
// fract(t); each is read (the nearest, transparent past the edge), its color multiplied by its alpha, and the
// four mixed; out = that, times show.x.
std::vector<std::uint32_t> plane_fragment_shader()
{
    Module m;
    Id const float_type = m.type_float();
    Id const vec2 = m.type_vector(float_type, 2);
    PlaneBlock const block = declare_plane(m);
    Id const vec4 = block.vec4;
    Id const coordinate = m.variable(StorageClass::Input, vec2);
    m.decorate(coordinate, Decoration::Location, { 0 });
    Id const out = m.variable(StorageClass::Output, vec4);
    m.decorate(out, Decoration::Location, { 0 });
    Id const sampled = m.type_sampled_image(m.type_image_2d());
    Id const picture = m.variable(StorageClass::UniformConstant, sampled);
    m.decorate(picture, Decoration::DescriptorSet, { 0 });
    m.decorate(picture, Decoration::Binding, { 0 });

    Id const main = m.begin_function(m.type_void());
    Id const half = m.constant_composite(vec2, { m.constant_float(0.5f), m.constant_float(0.5f) });
    Id const shown = plane_member(m, block, 5);
    Id const held = m.glsl(Glsl::FClamp, vec2,
        { m.load(vec2, coordinate), m.emit(Op::VectorShuffle, vec2, { shown, shown, 1, 1 }), m.emit(Op::VectorShuffle, vec2, { shown, shown, 2, 3 }) });
    Id const t = m.emit(Op::FSub, vec2, { held, half });
    Id const weight = m.glsl(Glsl::Fract, vec2, { t });
    Id const first = m.emit(Op::FAdd, vec2, { m.glsl(Glsl::Floor, vec2, { t }), half });
    Id const scale = plane_member(m, block, 4);
    Id const pixel = m.emit(Op::VectorShuffle, vec2, { scale, scale, 2, 3 });
    Id const image = m.load(sampled, picture);
    auto const tap = [&](float across, float down) {
        Id const step = m.constant_composite(vec2, { m.constant_float(across), m.constant_float(down) });
        Id const at = m.emit(Op::FMul, vec2, { m.emit(Op::FAdd, vec2, { first, step }), pixel });
        Id const read = m.emit(Op::ImageSampleImplicitLod, vec4, { image, at });
        Id const alpha = m.emit(Op::CompositeExtract, float_type, { read, 3 });
        Id const premultiplied = m.emit(Op::VectorTimesScalar, vec4, { read, alpha });
        return m.emit(Op::CompositeConstruct, vec4,
            { m.emit(Op::CompositeExtract, float_type, { premultiplied, 0 }), m.emit(Op::CompositeExtract, float_type, { premultiplied, 1 }),
                m.emit(Op::CompositeExtract, float_type, { premultiplied, 2 }), alpha });
    };
    Id const wx = m.emit(Op::CompositeExtract, float_type, { weight, 0 });
    Id const wy = m.emit(Op::CompositeExtract, float_type, { weight, 1 });
    auto const mixed = [&](Id a, Id b, Id by) {
        return m.glsl(Glsl::FMix, vec4, { a, b, m.emit(Op::CompositeConstruct, vec4, { by, by, by, by }) });
    };
    Id const upper = mixed(tap(0, 0), tap(1, 0), wx);
    Id const lower = mixed(tap(0, 1), tap(1, 1), wx);
    Id const whole = mixed(upper, lower, wy);
    Id const show = m.emit(Op::CompositeExtract, float_type, { shown, 0 });
    m.store(out, m.emit(Op::VectorTimesScalar, vec4, { whole, show }));
    m.end_function();
    m.entry_point(ExecutionModel::Fragment, main, "main", { coordinate, out });
    m.origin_upper_left(main);
    return m.words();
}

std::vector<std::uint32_t> fill_fragment_shader()
{
    Module m;
    Constants const constants = declare_constants(m);
    Id const out = m.variable(StorageClass::Output, constants.vec4);
    m.decorate(out, Decoration::Location, { 0 });
    Id const main = m.begin_function(m.type_void());
    m.store(out, load_member(m, constants, 2));
    m.end_function();
    m.entry_point(ExecutionModel::Fragment, main, "main", { out });
    m.origin_upper_left(main);
    return m.words();
}

}
