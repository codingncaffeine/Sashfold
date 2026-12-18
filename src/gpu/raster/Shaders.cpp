#include "gpu/raster/Shaders.h"

#include "gpu/Spirv.h"

namespace sashfold::gpu::raster {

namespace {

using namespace spirv;

// What both fragment shaders begin with: the constants, the pixel's place
// in the target, and the clip's coverage there.
struct Common {
    Id float_type = 0;
    Id vec2 = 0;
    Id vec4 = 0;
    Id constants = 0;
    Id member_pointer = 0;
    Id frag_coord = 0;
    Id sampled = 0;
    Id clip = 0;
    Id out = 0;
};

Common declare_common(Module& m)
{
    Common c;
    c.float_type = m.type_float();
    c.vec2 = m.type_vector(c.float_type, 2);
    c.vec4 = m.type_vector(c.float_type, 4);
    Id const block = m.type_struct({ c.vec4, c.vec4, c.vec4, c.vec4 });
    m.decorate(block, Decoration::Block);
    for (std::uint32_t member = 0; member < 4; ++member)
        m.decorate_member(block, member, Decoration::Offset, { member * 16 });
    c.constants = m.variable(StorageClass::PushConstant, block);
    c.member_pointer = m.type_pointer(StorageClass::PushConstant, c.vec4);
    c.frag_coord = m.variable(StorageClass::Input, c.vec4);
    m.decorate(c.frag_coord, Decoration::BuiltIn, { static_cast<std::uint32_t>(BuiltIn::FragCoord) });
    c.out = m.variable(StorageClass::Output, c.vec4);
    m.decorate(c.out, Decoration::Location, { 0 });
    c.sampled = m.type_sampled_image(m.type_image_2d());
    c.clip = m.variable(StorageClass::UniformConstant, c.sampled);
    m.decorate(c.clip, Decoration::DescriptorSet, { 1 });
    m.decorate(c.clip, Decoration::Binding, { 0 });
    return c;
}

Id member(Module& m, Common const& c, std::int32_t index)
{
    return m.load(c.vec4, m.emit(Op::AccessChain, c.member_pointer, { c.constants, m.constant_int(index) }));
}

// texture(clip, (gl_FragCoord.xy - clip.xy) * clip.zw).r
Id coverage(Module& m, Common const& c)
{
    Id const placed = member(m, c, 3);
    Id const pixel = m.load(c.vec4, c.frag_coord);
    Id const at = m.emit(Op::VectorShuffle, c.vec2, { pixel, pixel, 0, 1 });
    Id const corner = m.emit(Op::VectorShuffle, c.vec2, { placed, placed, 0, 1 });
    Id const scale = m.emit(Op::VectorShuffle, c.vec2, { placed, placed, 2, 3 });
    Id const where = m.emit(Op::FMul, c.vec2, { m.emit(Op::FSub, c.vec2, { at, corner }), scale });
    Id const covered = m.emit(Op::ImageSampleImplicitLod, c.vec4, { m.load(c.sampled, c.clip), where });
    return m.emit(Op::CompositeExtract, c.float_type, { covered, 0 });
}

}

std::vector<std::uint32_t> picture_fragment_shader()
{
    Module m;
    Common const c = declare_common(m);
    Id const coordinate = m.variable(StorageClass::Input, c.vec2);
    m.decorate(coordinate, Decoration::Location, { 0 });
    Id const picture = m.variable(StorageClass::UniformConstant, c.sampled);
    m.decorate(picture, Decoration::DescriptorSet, { 0 });
    m.decorate(picture, Decoration::Binding, { 0 });

    Id const main = m.begin_function(m.type_void());
    Id const pixel = m.emit(Op::ImageSampleImplicitLod, c.vec4, { m.load(c.sampled, picture), m.load(c.vec2, coordinate) });
    Id const tinted = m.emit(Op::FMul, c.vec4, { pixel, member(m, c, 2) });
    m.store(c.out, m.emit(Op::VectorTimesScalar, c.vec4, { tinted, coverage(m, c) }));
    m.end_function();
    m.entry_point(ExecutionModel::Fragment, main, "main", { coordinate, c.frag_coord, c.out });
    m.origin_upper_left(main);
    return m.words();
}

std::vector<std::uint32_t> fill_fragment_shader()
{
    Module m;
    Common const c = declare_common(m);
    Id const main = m.begin_function(m.type_void());
    m.store(c.out, m.emit(Op::VectorTimesScalar, c.vec4, { member(m, c, 2), coverage(m, c) }));
    m.end_function();
    m.entry_point(ExecutionModel::Fragment, main, "main", { c.frag_coord, c.out });
    m.origin_upper_left(main);
    return m.words();
}

}
