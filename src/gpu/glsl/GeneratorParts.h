#pragma once

// The code generator itself: Generator.cpp has its types, variables,
// statements and the stage's entry; GeneratorExpressions.cpp its
// expressions, built-in functions and texture reads.

#include "gpu/Spirv.h"
#include "gpu/glsl/Builtins.h"
#include "gpu/glsl/Generator.h"
#include "gpu/glsl/Layout.h"

#include <functional>
#include <map>
#include <tuple>
#include <unordered_map>

namespace sashfold::gpu::glsl {

using spirv::Id;
using spirv::Op;

// Something that can be read and, unless it is a uniform, written: a
// variable or a part of one, as a pointer and the indices that lead from it.
struct Place {
    Id base = 0;
    spirv::StorageClass storage = spirv::StorageClass::Function;
    std::vector<Id> chain;
    // What is there, before any components are picked.
    Type type;
    // Inside a uniform block: what is read is laid out as the block has it
    // and made into a plain value after.
    bool laid_out = false;
    bool row_major = false;
    // The components picked from the vector there.
    std::uint8_t swizzle[4] = { 0, 0, 0, 0 };
    int swizzle_count = 0;
    // The place is a uniform block's instance (`element` -1: the array of
    // its instances) and not yet one of its members.
    Block const* block = nullptr;
    int element = 0;
};

// One sampler of an expression: known where it stands, or chosen from
// several by an index only known when the shader runs.
struct SamplerPick {
    Id pointer = 0;
    Id index = 0;
    std::vector<SamplerPick> options;
};

// What a variable of the shader is in the module.
struct VariableInfo {
    bool made = false;
    Place place;
    // Its samplers, element by element.
    std::vector<Id> samplers;
};

// The words a module may grow to: past it the program is refused.
constexpr std::size_t largest_module = 16u << 20;

class Generator {
public:
    Generator(ShaderData const& shader, StagePlan const& plan)
        : m_shader(shader)
        , m_plan(plan)
    {
    }

    Generated run();

private:
    // Types and constants.
    Id scalar_id(Base base);
    Id numeric_id(Base base, int rows, int columns);
    Id type_id(Type const& type);
    Id struct_id(Structure const* structure);
    Id image_id(SamplerKind kind);
    Id sampled_id(SamplerKind kind);
    Id block_type_id(Type const& type, bool row_major);
    Id block_struct_id(Structure const* structure, bool row_major, bool is_block);
    int field_slot(Structure const& structure, int member) const;
    Id null_of(Type const& type);
    Id constant_of(Type const& type, Words const& words, std::size_t& at);
    Id int_constant(int value) { return m.constant_int(value); }
    Id splat(Type const& vector, Id scalar);
    Id ext(std::uint32_t instruction, Id type, std::initializer_list<Id> operands);
    Id pointer_type(spirv::StorageClass storage, Id pointee) { return m.type_pointer(storage, pointee); }
    bool failed();
    void fail(std::string const& what);

    // Variables.
    void make_globals();
    void make_default_block();
    void make_blocks();
    VariableInfo& info(Variable const* variable);
    void make_global(Variable const* variable);
    void make_builtin(Variable const* variable);
    Id interface_variable(spirv::StorageClass storage, Type const& type, Variable const* variable, int location);
    Place temp_place(Id value, Type const& type);

    // Blocks of instructions.
    void begin_block(Id label);
    void branch(Id target);
    void ensure_open();

    // Functions and statements.
    void make_functions();
    void make_function(Function const* function);
    void make_entry();
    void statement(Stmt const* statement);
    void if_chain(Stmt const* statement);
    void loop(Stmt const* statement);
    void switch_statement(Stmt const* statement);
    void declaration(Stmt const* statement);

    // Expressions.
    Id rvalue(Expr const* expr);
    bool addressable(Expr const* expr) const;
    Place place_of(Expr const* expr);
    void apply_index(Place& place, Expr const* index);
    Id clamped_index(Expr const* index, int size);
    Id pointer_to(Place const& place);
    Id load(Place const& place);
    void store(Place const& place, Id value);
    Id from_block(Id value, Type const& type, bool row_major, bool is_block);
    Id swizzled(Id value, Type const& vector, std::uint8_t const* components, int count);
    Id unary(Expr const* expr);
    Id binary(Expr const* expr);
    Id arithmetic(Operator op, Type const& left_type, Id left, Type const& right_type, Id right, Type const& result);
    Id equal(Type const& type, Id left, Id right);
    Id assign(Expr const* expr);
    Id ternary(Expr const* expr);
    Id construct(Expr const* expr);
    Id convert(Id value, Type const& from, Base to);
    Id call(Expr const* expr);
    Id builtin(Expr const* expr);
    Id texture(Expr const* expr, Id sampler, std::vector<Id> const& args);
    Id part_value(Expr const* expr);
    Id widen(Id value, Type const& from, Type const& to);
    Id scalar_of(Id value, Type const& type, int component);
    bool has_side_effects(Expr const* expr) const;
    std::vector<SamplerPick> picks_of(Expr const* expr);
    Id with_samplers(std::vector<SamplerPick>& picks, Type const& result, std::function<Id(std::vector<Id> const&)> const& emit);
    std::vector<Id> columns_of(Id matrix, Type const& type);

    ShaderData const& m_shader;
    StagePlan const& m_plan;
    spirv::Module m;
    bool m_failed = false;
    std::string m_error;
    bool m_terminated = true;

    std::unordered_map<Structure const*, Id> m_structs;
    std::map<std::tuple<Structure const*, bool, bool>, Id> m_block_structs;
    std::map<std::tuple<Id, int, int>, Id> m_block_arrays;
    std::vector<VariableInfo> m_variables;
    std::vector<Id> m_function_ids;
    std::vector<Id> m_interface;
    // A block's variable for each of its instances.
    std::vector<std::vector<Id>> m_block_variables;
    Id m_default_block = 0;
    std::unordered_map<Variable const*, int> m_default_members;
    std::unordered_map<Expr const*, Id> m_sampler_indices;
    // What break and continue go to.
    std::vector<Id> m_break_targets;
    std::vector<Id> m_continue_targets;
    Function const* m_function = nullptr;

    // The stage's real outputs and what the entry copies into them.
    Id m_position_output = 0;
    Id m_point_size_output = 0;
    Id m_depth_range_block = 0;
    Id m_point_coord_input = 0;
    Id m_frag_coord_input = 0;
    std::vector<Id> m_color_outputs;
    struct Shadow {
        Capture capture;
        Id output = 0;
    };
    std::vector<Shadow> m_shadows;
    // Outputs set to zero as the stage starts.
    std::vector<std::pair<Id, Type>> m_zeroed;
};

}
