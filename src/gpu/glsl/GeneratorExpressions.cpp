#include "gpu/glsl/GeneratorParts.h"

#include <algorithm>

namespace sashfold::gpu::glsl {

using spirv::StorageClass;

namespace {

// The extended instructions of GLSL.std.450, by the specification's numbers.
namespace std450 {
constexpr std::uint32_t Round = 1;
constexpr std::uint32_t RoundEven = 2;
constexpr std::uint32_t Trunc = 3;
constexpr std::uint32_t FAbs = 4;
constexpr std::uint32_t SAbs = 5;
constexpr std::uint32_t FSign = 6;
constexpr std::uint32_t SSign = 7;
constexpr std::uint32_t Floor = 8;
constexpr std::uint32_t Ceil = 9;
constexpr std::uint32_t Fract = 10;
constexpr std::uint32_t Radians = 11;
constexpr std::uint32_t Degrees = 12;
constexpr std::uint32_t Sin = 13;
constexpr std::uint32_t Cos = 14;
constexpr std::uint32_t Tan = 15;
constexpr std::uint32_t Asin = 16;
constexpr std::uint32_t Acos = 17;
constexpr std::uint32_t Atan = 18;
constexpr std::uint32_t Sinh = 19;
constexpr std::uint32_t Cosh = 20;
constexpr std::uint32_t Tanh = 21;
constexpr std::uint32_t Asinh = 22;
constexpr std::uint32_t Acosh = 23;
constexpr std::uint32_t Atanh = 24;
constexpr std::uint32_t Atan2 = 25;
constexpr std::uint32_t Pow = 26;
constexpr std::uint32_t Exp = 27;
constexpr std::uint32_t Log = 28;
constexpr std::uint32_t Exp2 = 29;
constexpr std::uint32_t Log2 = 30;
constexpr std::uint32_t Sqrt = 31;
constexpr std::uint32_t InverseSqrt = 32;
constexpr std::uint32_t Determinant = 33;
constexpr std::uint32_t MatrixInverse = 34;
constexpr std::uint32_t ModfStruct = 36;
constexpr std::uint32_t FMin = 37;
constexpr std::uint32_t UMin = 38;
constexpr std::uint32_t SMin = 39;
constexpr std::uint32_t FMax = 40;
constexpr std::uint32_t UMax = 41;
constexpr std::uint32_t SMax = 42;
constexpr std::uint32_t FClamp = 43;
constexpr std::uint32_t UClamp = 44;
constexpr std::uint32_t SClamp = 45;
constexpr std::uint32_t FMix = 46;
constexpr std::uint32_t Step = 48;
constexpr std::uint32_t SmoothStep = 49;
constexpr std::uint32_t PackSnorm2x16 = 56;
constexpr std::uint32_t PackUnorm2x16 = 57;
constexpr std::uint32_t PackHalf2x16 = 58;
constexpr std::uint32_t UnpackSnorm2x16 = 60;
constexpr std::uint32_t UnpackUnorm2x16 = 61;
constexpr std::uint32_t UnpackHalf2x16 = 62;
constexpr std::uint32_t Length = 66;
constexpr std::uint32_t Distance = 67;
constexpr std::uint32_t Cross = 68;
constexpr std::uint32_t Normalize = 69;
constexpr std::uint32_t FaceForward = 70;
constexpr std::uint32_t Reflect = 71;
constexpr std::uint32_t Refract = 72;
}

// What follows a texture read's coordinate, as SPIR-V marks it.
constexpr std::uint32_t image_bias = 1;
constexpr std::uint32_t image_lod = 2;
constexpr std::uint32_t image_grad = 4;
constexpr std::uint32_t image_const_offset = 8;

bool is_step(Operator op)
{
    return op == Operator::PreIncrement || op == Operator::PreDecrement || op == Operator::PostIncrement || op == Operator::PostDecrement;
}

}

Id Generator::rvalue(Expr const* expr)
{
    Type const& type = expr->type;
    bool const has_value = !type.is_void() && scalar_count(type, 1) > 0;
    if (failed())
        return has_value ? null_of(type) : 0;
    if (expr->value && !contains_sampler(type)) {
        std::size_t at = 0;
        return constant_of(type, *expr->value, at);
    }
    switch (expr->kind) {
    case ExprKind::Constant:
        return has_value ? null_of(type) : 0;
    case ExprKind::Variable:
    case ExprKind::Index:
    case ExprKind::Field:
    case ExprKind::Swizzle:
        return has_value ? part_value(expr) : 0;
    case ExprKind::Unary:
        return unary(expr);
    case ExprKind::Binary:
        return binary(expr);
    case ExprKind::Assign:
        return assign(expr);
    case ExprKind::Ternary:
        return ternary(expr);
    case ExprKind::Call:
        return call(expr);
    case ExprKind::Builtin:
        return builtin(expr);
    case ExprKind::Construct:
        return construct(expr);
    case ExprKind::Comma:
        rvalue(expr->args[0]);
        return rvalue(expr->args[1]);
    }
    return 0;
}

bool Generator::addressable(Expr const* expr) const
{
    while (expr->kind == ExprKind::Index || expr->kind == ExprKind::Field || expr->kind == ExprKind::Swizzle)
        expr = expr->args[0];
    return expr->kind == ExprKind::Variable;
}

// A variable, or a part of something: read through its place when it has
// one, picked out of the whole value when it has none.
Id Generator::part_value(Expr const* expr)
{
    if (addressable(expr))
        return load(place_of(expr));
    Expr const* base = expr->args[0];
    Id const whole = rvalue(base);
    Id const type = type_id(expr->type);
    if (expr->kind == ExprKind::Field)
        return m.emit(Op::CompositeExtract, type, { whole, static_cast<std::uint32_t>(field_slot(*base->type.structure, expr->member)) });
    if (expr->kind == ExprKind::Swizzle)
        return swizzled(whole, base->type, expr->swizzle, expr->swizzle_count);
    Expr const* index = expr->args[1];
    if (index->value)
        return m.emit(Op::CompositeExtract, type, { whole, (*index->value)[0] });
    if (base->type.is_vector())
        return m.emit(Op::VectorExtractDynamic, type, { whole, clamped_index(index, base->type.rows) });
    Place place = temp_place(whole, base->type);
    apply_index(place, index);
    return load(place);
}

Place Generator::place_of(Expr const* expr)
{
    if (expr->kind == ExprKind::Variable)
        return info(expr->variable).place;
    if (expr->kind == ExprKind::Index) {
        Place place = place_of(expr->args[0]);
        apply_index(place, expr->args[1]);
        return place;
    }
    if (expr->kind == ExprKind::Field) {
        Place place = place_of(expr->args[0]);
        if (!place.type.is_struct())
            return place;
        Field const& field = place.type.structure->fields[static_cast<std::size_t>(expr->member)];
        if (place.block) {
            place.chain.push_back(int_constant(expr->member));
            place.row_major = field.row_major;
            place.block = nullptr;
        } else {
            place.chain.push_back(int_constant(field_slot(*place.type.structure, expr->member)));
        }
        place.type = field.type;
        return place;
    }
    if (expr->kind == ExprKind::Swizzle) {
        Place place = place_of(expr->args[0]);
        std::uint8_t picked[4] = { 0, 0, 0, 0 };
        for (int i = 0; i < expr->swizzle_count; ++i)
            picked[i] = place.swizzle_count > 0 ? place.swizzle[expr->swizzle[i]] : expr->swizzle[i];
        if (expr->swizzle_count == 1) {
            // One component is a place of its own.
            place.chain.push_back(int_constant(picked[0]));
            place.type = scalar_type(place.type.base);
            place.swizzle_count = 0;
            return place;
        }
        std::copy(picked, picked + 4, place.swizzle);
        place.swizzle_count = expr->swizzle_count;
        return place;
    }
    // Not a place: its value in a variable of its own.
    return temp_place(rvalue(expr), expr->type);
}

// An index that is not a constant is held inside what it indexes.
Id Generator::clamped_index(Expr const* index, int size)
{
    Id const value = rvalue(index);
    if (index->type.base == Base::UInt)
        return ext(std450::UMin, m.type_int(false), { value, m.constant_uint(static_cast<std::uint32_t>(size - 1)) });
    return ext(std450::SClamp, m.type_int(true), { value, int_constant(0), int_constant(size - 1) });
}

void Generator::apply_index(Place& place, Expr const* index)
{
    if (place.block && place.element < 0) {
        // One of a block's instances: the index is a constant.
        std::size_t at_block = 0;
        while (at_block < m_shader.blocks.size() && m_shader.blocks[at_block] != place.block)
            ++at_block;
        std::uint32_t const element = index->value ? (*index->value)[0] : 0;
        if (at_block < m_block_variables.size() && element < m_block_variables[at_block].size())
            place.base = m_block_variables[at_block][element];
        place.element = static_cast<int>(element);
        place.type.array = 0;
        return;
    }
    if (place.swizzle_count > 0) {
        // v.zyx[i]: the component the index picks among those picked.
        if (index->value) {
            place.chain.push_back(int_constant(place.swizzle[(*index->value)[0] & 3]));
        } else {
            std::vector<Id> parts;
            for (int i = 0; i < place.swizzle_count; ++i)
                parts.push_back(m.constant_uint(place.swizzle[i]));
            Id const uint_type = m.type_int(false);
            Id const table = m.constant_composite(m.type_vector(uint_type, static_cast<std::uint32_t>(place.swizzle_count)), parts);
            place.chain.push_back(m.emit(Op::VectorExtractDynamic, uint_type, { table, clamped_index(index, place.swizzle_count) }));
        }
        place.swizzle_count = 0;
        place.type = scalar_type(place.type.base);
        return;
    }
    Type const type = place.type;
    int const size = type.is_array() ? type.array : type.is_matrix() ? type.columns
                                                                     : type.rows;
    if (place.laid_out && place.row_major && type.is_matrix()) {
        // A matrix stored row by row is read whole and indexed as a value.
        Id const whole = load(place);
        place = temp_place(whole, type);
    }
    place.chain.push_back(index->value ? int_constant(static_cast<int>((*index->value)[0])) : clamped_index(index, size));
    place.type = type.is_array() ? type.element() : type.is_matrix() ? vector_type(Base::Float, type.rows)
                                                                     : scalar_type(type.base);
}

Id Generator::pointer_to(Place const& place)
{
    if (place.chain.empty())
        return place.base;
    Id const pointee = place.block ? block_struct_id(place.block->structure, false, true) : place.laid_out ? block_type_id(place.type, place.row_major)
                                                                                                          : type_id(place.type);
    std::vector<std::uint32_t> operands { place.base };
    operands.insert(operands.end(), place.chain.begin(), place.chain.end());
    return m.emit(Op::AccessChain, pointer_type(place.storage, pointee), operands);
}

Id Generator::swizzled(Id value, Type const& vector, std::uint8_t const* components, int count)
{
    Id const scalar = scalar_id(vector.base);
    if (count == 1)
        return m.emit(Op::CompositeExtract, scalar, { value, components[0] });
    std::vector<std::uint32_t> operands { value, value };
    for (int i = 0; i < count; ++i)
        operands.push_back(components[i]);
    return m.emit(Op::VectorShuffle, m.type_vector(scalar, static_cast<std::uint32_t>(count)), operands);
}

Id Generator::load(Place const& place)
{
    Type result = place.type;
    if (place.swizzle_count > 0)
        result = vector_type(place.type.base, place.swizzle_count);
    if (!place.base || (place.block && place.element < 0))
        return scalar_count(result, 1) > 0 ? null_of(result) : 0;
    Id const pointee = place.block ? block_struct_id(place.block->structure, false, true) : place.laid_out ? block_type_id(place.type, place.row_major)
                                                                                                          : type_id(place.type);
    Id value = m.load(pointee, pointer_to(place));
    if (place.laid_out)
        value = from_block(value, place.type, place.row_major, place.block != nullptr);
    if (place.swizzle_count > 0)
        value = swizzled(value, place.type, place.swizzle, place.swizzle_count);
    return value;
}

void Generator::store(Place const& place, Id value)
{
    if (!place.base || place.laid_out || !value)
        return;
    if (place.swizzle_count == 0) {
        m.store(pointer_to(place), value);
        return;
    }
    Id const scalar = scalar_id(place.type.base);
    for (int i = 0; i < place.swizzle_count; ++i) {
        Place part = place;
        part.swizzle_count = 0;
        part.chain.push_back(int_constant(place.swizzle[i]));
        part.type = scalar_type(place.type.base);
        m.store(pointer_to(part), m.emit(Op::CompositeExtract, scalar, { value, static_cast<std::uint32_t>(i) }));
    }
}

// What was read from a uniform block as a plain value: its arrays and
// structures put together again without their layout, its bools made of
// the integers that held them.
Id Generator::from_block(Id value, Type const& type, bool row_major, bool is_block)
{
    if (failed())
        return null_of(type);
    if (type.is_array()) {
        if (type.array > 32768) {
            fail("a uniform array is too large to be read whole");
            return null_of(type);
        }
        Id const element = block_type_id(type.element(), row_major);
        std::vector<std::uint32_t> parts;
        for (int i = 0; i < type.array; ++i)
            parts.push_back(from_block(m.emit(Op::CompositeExtract, element, { value, static_cast<std::uint32_t>(i) }), type.element(), row_major, false));
        return m.emit(Op::CompositeConstruct, type_id(type), parts);
    }
    if (type.base == Base::Struct) {
        std::vector<std::uint32_t> parts;
        std::uint32_t slot = 0;
        for (Field const& field : type.structure->fields) {
            if (scalar_count(field.type, 1) == 0)
                continue;
            bool const by_rows = is_block ? field.row_major : row_major;
            Id const part = m.emit(Op::CompositeExtract, block_type_id(field.type, by_rows), { value, slot++ });
            parts.push_back(from_block(part, field.type, by_rows, false));
        }
        return m.emit(Op::CompositeConstruct, type_id(type), parts);
    }
    if (type.base == Base::Bool) {
        Id const held = numeric_id(Base::UInt, type.rows, 1);
        return m.emit(Op::INotEqual, numeric_id(Base::Bool, type.rows, 1), { value, m.constant_null(held) });
    }
    return value;
}

std::vector<Id> Generator::columns_of(Id matrix, Type const& type)
{
    std::vector<Id> columns;
    Id const vector = numeric_id(Base::Float, type.rows, 1);
    for (std::uint32_t c = 0; c < type.columns; ++c)
        columns.push_back(m.emit(Op::CompositeExtract, vector, { matrix, c }));
    return columns;
}

// A scalar as the vector another operand is.
Id Generator::widen(Id value, Type const& from, Type const& to)
{
    if (!from.is_scalar() || !to.is_vector())
        return value;
    return splat(vector_type(from.base, to.rows), value);
}

bool Generator::has_side_effects(Expr const* expr) const
{
    if (expr->kind == ExprKind::Assign || expr->kind == ExprKind::Call)
        return true;
    if (expr->kind == ExprKind::Unary && is_step(expr->op))
        return true;
    if (expr->kind == ExprKind::Builtin && expr->builtin->out_parameter != 0xff)
        return true;
    return std::any_of(expr->args.begin(), expr->args.end(), [&](Expr const* arg) { return has_side_effects(arg); });
}

Id Generator::arithmetic(Operator op, Type const& left_type, Id left, Type const& right_type, Id right, Type const& result)
{
    Id const type = type_id(result);
    Base const base = left_type.base;
    if (op == Operator::Multiply && base == Base::Float) {
        if (left_type.is_matrix() && right_type.is_matrix())
            return m.emit(Op::MatrixTimesMatrix, type, { left, right });
        if (left_type.is_matrix() && right_type.is_vector())
            return m.emit(Op::MatrixTimesVector, type, { left, right });
        if (left_type.is_vector() && right_type.is_matrix())
            return m.emit(Op::VectorTimesMatrix, type, { left, right });
        if (left_type.is_matrix() && right_type.is_scalar())
            return m.emit(Op::MatrixTimesScalar, type, { left, right });
        if (left_type.is_scalar() && right_type.is_matrix())
            return m.emit(Op::MatrixTimesScalar, type, { right, left });
        if (left_type.is_vector() && right_type.is_scalar())
            return m.emit(Op::VectorTimesScalar, type, { left, right });
        if (left_type.is_scalar() && right_type.is_vector())
            return m.emit(Op::VectorTimesScalar, type, { right, left });
    }
    if (result.is_matrix()) {
        // Component by component: column by column.
        Type const column = vector_type(Base::Float, result.rows);
        std::vector<Id> lefts = left_type.is_matrix() ? columns_of(left, left_type) : std::vector<Id>(result.columns, splat(column, left));
        std::vector<Id> rights = right_type.is_matrix() ? columns_of(right, right_type) : std::vector<Id>(result.columns, splat(column, right));
        std::vector<std::uint32_t> columns;
        for (std::size_t c = 0; c < result.columns; ++c)
            columns.push_back(arithmetic(op, column, lefts[c], column, rights[c], column));
        return m.emit(Op::CompositeConstruct, type, columns);
    }
    left = widen(left, left_type, result);
    right = widen(right, right_type, result);
    Op code = Op::FAdd;
    switch (op) {
    case Operator::Add:
        code = base == Base::Float ? Op::FAdd : Op::IAdd;
        break;
    case Operator::Subtract:
        code = base == Base::Float ? Op::FSub : Op::ISub;
        break;
    case Operator::Multiply:
        code = base == Base::Float ? Op::FMul : Op::IMul;
        break;
    case Operator::Divide:
        code = base == Base::Float ? Op::FDiv : base == Base::Int ? Op::SDiv
                                                                  : Op::UDiv;
        break;
    case Operator::Modulo:
        code = base == Base::Int ? Op::SRem : Op::UMod;
        break;
    case Operator::ShiftLeft:
        code = Op::ShiftLeftLogical;
        break;
    case Operator::ShiftRight:
        code = base == Base::Int ? Op::ShiftRightArithmetic : Op::ShiftRightLogical;
        break;
    case Operator::BitAnd:
        code = Op::BitwiseAnd;
        break;
    case Operator::BitOr:
        code = Op::BitwiseOr;
        break;
    case Operator::BitXor:
        code = Op::BitwiseXor;
        break;
    default:
        break;
    }
    return m.emit(code, type, { left, right });
}

Id Generator::equal(Type const& type, Id left, Id right)
{
    Id const boolean = m.type_bool();
    if (failed())
        return m.constant_bool(true);
    auto const all_of = [&](std::vector<Id> const& parts) -> Id {
        if (parts.empty())
            return m.constant_bool(true);
        Id whole = parts[0];
        for (std::size_t i = 1; i < parts.size(); ++i)
            whole = m.emit(Op::LogicalAnd, boolean, { whole, parts[i] });
        return whole;
    };
    if (type.is_array()) {
        Id const element = type_id(type.element());
        std::vector<Id> parts;
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(type.array) && !failed(); ++i)
            parts.push_back(equal(type.element(), m.emit(Op::CompositeExtract, element, { left, i }), m.emit(Op::CompositeExtract, element, { right, i })));
        return all_of(parts);
    }
    if (type.base == Base::Struct) {
        std::vector<Id> parts;
        std::uint32_t slot = 0;
        for (Field const& field : type.structure->fields) {
            if (scalar_count(field.type, 1) == 0)
                continue;
            Id const part = type_id(field.type);
            parts.push_back(equal(field.type, m.emit(Op::CompositeExtract, part, { left, slot }), m.emit(Op::CompositeExtract, part, { right, slot })));
            ++slot;
        }
        return all_of(parts);
    }
    if (type.is_matrix()) {
        Type const column = vector_type(Base::Float, type.rows);
        std::vector<Id> const lefts = columns_of(left, type);
        std::vector<Id> const rights = columns_of(right, type);
        std::vector<Id> parts;
        for (std::size_t c = 0; c < lefts.size(); ++c)
            parts.push_back(equal(column, lefts[c], rights[c]));
        return all_of(parts);
    }
    Op const code = type.base == Base::Float ? Op::FOrdEqual : type.base == Base::Bool ? Op::LogicalEqual
                                                                                       : Op::IEqual;
    if (type.is_scalar())
        return m.emit(code, boolean, { left, right });
    Id const each = m.emit(code, m.type_vector(boolean, type.rows), { left, right });
    return m.emit(Op::All, boolean, { each });
}

Id Generator::unary(Expr const* expr)
{
    Expr const* operand = expr->args[0];
    Type const& type = expr->type;
    Id const type_number = type_id(type);
    if (is_step(expr->op)) {
        Place const place = place_of(operand);
        Id const old = load(place);
        Type const one_type = scalar_type(type.base);
        Id const one = type.base == Base::Float ? m.constant_float(1.0f) : type.base == Base::Int ? m.constant_int(1)
                                                                                                  : m.constant_uint(1);
        bool const up = expr->op == Operator::PreIncrement || expr->op == Operator::PostIncrement;
        Id const next = arithmetic(up ? Operator::Add : Operator::Subtract, type, old, one_type, one, type);
        store(place, next);
        return expr->op == Operator::PreIncrement || expr->op == Operator::PreDecrement ? next : old;
    }
    Id const value = rvalue(operand);
    switch (expr->op) {
    case Operator::Negate:
        if (type.is_matrix()) {
            Type const column = vector_type(Base::Float, type.rows);
            std::vector<std::uint32_t> columns;
            for (Id const part : columns_of(value, type))
                columns.push_back(m.emit(Op::FNegate, type_id(column), { part }));
            return m.emit(Op::CompositeConstruct, type_number, columns);
        }
        return m.emit(type.base == Base::Float ? Op::FNegate : Op::SNegate, type_number, { value });
    case Operator::LogicalNot:
        return m.emit(Op::LogicalNot, type_number, { value });
    case Operator::BitNot:
        return m.emit(Op::Not, type_number, { value });
    default:
        return value;
    }
}

Id Generator::binary(Expr const* expr)
{
    Expr const* a = expr->args[0];
    Expr const* b = expr->args[1];
    Operator const op = expr->op;
    Id const boolean = m.type_bool();
    if (op == Operator::LogicalAnd || op == Operator::LogicalOr) {
        Id const left = rvalue(a);
        if (!has_side_effects(b))
            return m.emit(op == Operator::LogicalAnd ? Op::LogicalAnd : Op::LogicalOr, boolean, { left, rvalue(b) });
        // The right side is worked out only when the left has not settled it.
        Id const result = m.local_variable(boolean);
        m.store(result, left);
        Id const more = m.fresh_id();
        Id const merge = m.fresh_id();
        m.emit(Op::SelectionMerge, { merge, 0 });
        if (op == Operator::LogicalAnd)
            m.emit(Op::BranchConditional, { left, more, merge });
        else
            m.emit(Op::BranchConditional, { left, merge, more });
        m_terminated = true;
        begin_block(more);
        Id const right = rvalue(b);
        ensure_open();
        m.store(result, right);
        begin_block(merge);
        return m.load(boolean, result);
    }
    Id const left = rvalue(a);
    Id const right = rvalue(b);
    Base const base = a->type.base;
    switch (op) {
    case Operator::LogicalXor:
        return m.emit(Op::LogicalNotEqual, boolean, { left, right });
    case Operator::Equal:
        return equal(a->type, left, right);
    case Operator::NotEqual:
        return m.emit(Op::LogicalNot, boolean, { equal(a->type, left, right) });
    case Operator::Less:
        return m.emit(base == Base::Float ? Op::FOrdLessThan : base == Base::Int ? Op::SLessThan
                                                                                 : Op::ULessThan,
            boolean, { left, right });
    case Operator::Greater:
        return m.emit(base == Base::Float ? Op::FOrdGreaterThan : base == Base::Int ? Op::SGreaterThan
                                                                                    : Op::UGreaterThan,
            boolean, { left, right });
    case Operator::LessEqual:
        return m.emit(base == Base::Float ? Op::FOrdLessThanEqual : base == Base::Int ? Op::SLessThanEqual
                                                                                      : Op::ULessThanEqual,
            boolean, { left, right });
    case Operator::GreaterEqual:
        return m.emit(base == Base::Float ? Op::FOrdGreaterThanEqual : base == Base::Int ? Op::SGreaterThanEqual
                                                                                         : Op::UGreaterThanEqual,
            boolean, { left, right });
    default:
        return arithmetic(op, a->type, left, b->type, right, expr->type);
    }
}

Id Generator::assign(Expr const* expr)
{
    Place const place = place_of(expr->args[0]);
    Id const right = rvalue(expr->args[1]);
    if (expr->op == Operator::Assign) {
        store(place, right);
        return right;
    }
    Id const old = load(place);
    Id const next = arithmetic(expr->op, expr->args[0]->type, old, expr->args[1]->type, right, expr->args[0]->type);
    store(place, next);
    return next;
}

Id Generator::ternary(Expr const* expr)
{
    Type const& type = expr->type;
    Id const type_number = type_id(type);
    Id condition = rvalue(expr->args[0]);
    if (!has_side_effects(expr->args[1]) && !has_side_effects(expr->args[2]) && (type.is_scalar() || type.is_vector())) {
        Id const first = rvalue(expr->args[1]);
        Id const second = rvalue(expr->args[2]);
        if (type.is_vector())
            condition = splat(vector_type(Base::Bool, type.rows), condition);
        return m.emit(Op::Select, type_number, { condition, first, second });
    }
    // Only the side chosen is worked out.
    Id const result = m.local_variable(type_number);
    Id const then_label = m.fresh_id();
    Id const else_label = m.fresh_id();
    Id const merge = m.fresh_id();
    m.emit(Op::SelectionMerge, { merge, 0 });
    m.emit(Op::BranchConditional, { condition, then_label, else_label });
    m_terminated = true;
    begin_block(then_label);
    Id const first = rvalue(expr->args[1]);
    ensure_open();
    m.store(result, first);
    branch(merge);
    begin_block(else_label);
    Id const second = rvalue(expr->args[2]);
    ensure_open();
    m.store(result, second);
    begin_block(merge);
    return m.load(type_number, result);
}

// A scalar, or a vector of the same size, as another kind of scalar.
Id Generator::convert(Id value, Type const& from, Base to)
{
    if (from.base == to)
        return value;
    Type const result = from.with_base(to);
    Id const type = type_id(result);
    auto const both = [&](Id one, Id zero) -> Id {
        Id yes = one;
        Id no = zero;
        if (result.is_vector()) {
            yes = splat(result, one);
            no = splat(result, zero);
        }
        return m.emit(Op::Select, type, { value, yes, no });
    };
    Id const from_zero = m.constant_null(type_id(from));
    switch (to) {
    case Base::Float:
        if (from.base == Base::Int)
            return m.emit(Op::ConvertSToF, type, { value });
        if (from.base == Base::UInt)
            return m.emit(Op::ConvertUToF, type, { value });
        return both(m.constant_float(1.0f), m.constant_float(0.0f));
    case Base::Int:
        if (from.base == Base::Float)
            return m.emit(Op::ConvertFToS, type, { value });
        if (from.base == Base::UInt)
            return m.emit(Op::Bitcast, type, { value });
        return both(m.constant_int(1), m.constant_int(0));
    case Base::UInt:
        if (from.base == Base::Float)
            return m.emit(Op::ConvertFToU, type, { value });
        if (from.base == Base::Int)
            return m.emit(Op::Bitcast, type, { value });
        return both(m.constant_uint(1), m.constant_uint(0));
    default:
        if (from.base == Base::Float)
            return m.emit(Op::FUnordNotEqual, type, { value, from_zero });
        return m.emit(Op::INotEqual, type, { value, from_zero });
    }
}

// One scalar of a scalar, a vector or a matrix, counted column by column.
Id Generator::scalar_of(Id value, Type const& type, int component)
{
    Id const scalar = scalar_id(type.base);
    if (type.is_scalar())
        return value;
    if (type.is_matrix())
        return m.emit(Op::CompositeExtract, scalar, { value, static_cast<std::uint32_t>(component / type.rows), static_cast<std::uint32_t>(component % type.rows) });
    return m.emit(Op::CompositeExtract, scalar, { value, static_cast<std::uint32_t>(component) });
}

Id Generator::construct(Expr const* expr)
{
    Type const& type = expr->type;
    Id const type_number = type_id(type);
    if (type.is_array() || type.is_struct()) {
        std::vector<std::uint32_t> parts;
        for (Expr const* arg : expr->args)
            parts.push_back(rvalue(arg));
        return m.emit(Op::CompositeConstruct, type_number, parts);
    }
    Type const one = scalar_type(type.base);
    Id const zero = m.constant_null(type_id(one));
    auto const from_scalars = [&](std::vector<Id> const& scalars) -> Id {
        if (type.is_scalar())
            return scalars[0];
        Id const vector = numeric_id(type.base, type.rows, 1);
        std::vector<std::uint32_t> columns;
        for (int c = 0; c < type.columns; ++c) {
            std::vector<std::uint32_t> parts;
            for (int r = 0; r < type.rows; ++r)
                parts.push_back(scalars[static_cast<std::size_t>(c * type.rows + r)]);
            columns.push_back(m.emit(Op::CompositeConstruct, vector, parts));
        }
        if (type.columns == 1)
            return columns[0];
        return m.emit(Op::CompositeConstruct, type_number, columns);
    };
    std::vector<Id> scalars(static_cast<std::size_t>(type.components()), zero);
    if (expr->args.size() == 1 && expr->args[0]->type.is_scalar()) {
        Id const value = convert(rvalue(expr->args[0]), expr->args[0]->type, type.base);
        if (type.is_scalar())
            return value;
        if (type.is_vector())
            return splat(type, value);
        for (int i = 0; i < std::min<int>(type.columns, type.rows); ++i)
            scalars[static_cast<std::size_t>(i * type.rows + i)] = value;
        return from_scalars(scalars);
    }
    if (expr->args.size() == 1 && expr->args[0]->type.is_matrix() && type.is_matrix()) {
        Type const& from = expr->args[0]->type;
        Id const value = rvalue(expr->args[0]);
        for (int c = 0; c < type.columns; ++c) {
            for (int r = 0; r < type.rows; ++r) {
                Id part = c == r ? m.constant_float(1.0f) : m.constant_float(0.0f);
                if (c < from.columns && r < from.rows)
                    part = scalar_of(value, from, c * from.rows + r);
                scalars[static_cast<std::size_t>(c * type.rows + r)] = part;
            }
        }
        return from_scalars(scalars);
    }
    std::size_t filled = 0;
    for (Expr const* arg : expr->args) {
        // Every argument is worked out, whether or not all of it is used.
        Id const value = rvalue(arg);
        Type const arg_one = scalar_type(arg->type.base);
        for (int i = 0; i < arg->type.components() && filled < scalars.size(); ++i)
            scalars[filled++] = convert(scalar_of(value, arg->type, i), arg_one, type.base);
    }
    return from_scalars(scalars);
}

// The samplers of an expression whose type has samplers in it, element by
// element in the order the type has them.
std::vector<SamplerPick> Generator::picks_of(Expr const* expr)
{
    std::vector<SamplerPick> picks;
    if (expr->kind == ExprKind::Variable) {
        for (Id const pointer : info(expr->variable).samplers) {
            SamplerPick pick;
            pick.pointer = pointer;
            picks.push_back(std::move(pick));
        }
        return picks;
    }
    if (expr->kind == ExprKind::Comma) {
        rvalue(expr->args[0]);
        return picks_of(expr->args[1]);
    }
    if (expr->kind != ExprKind::Field && expr->kind != ExprKind::Index)
        return picks;
    Expr const* base = expr->args[0];
    std::vector<SamplerPick> all = picks_of(base);
    std::size_t const count = static_cast<std::size_t>(sampler_count(expr->type, 16384));
    if (expr->kind == ExprKind::Field) {
        std::size_t offset = 0;
        for (int i = 0; i < expr->member; ++i)
            offset += static_cast<std::size_t>(sampler_count(base->type.structure->fields[static_cast<std::size_t>(i)].type, 16384));
        for (std::size_t i = 0; i < count && offset + i < all.size(); ++i)
            picks.push_back(std::move(all[offset + i]));
        return picks;
    }
    Expr const* index = expr->args[1];
    std::size_t const elements = static_cast<std::size_t>(base->type.array > 0 ? base->type.array : 1);
    if (index->value) {
        std::size_t const from = static_cast<std::size_t>((*index->value)[0]) * count;
        for (std::size_t i = 0; i < count && from + i < all.size(); ++i)
            picks.push_back(std::move(all[from + i]));
        return picks;
    }
    // Which element is known only when the shader runs: each sampler is a
    // choice among the elements' own.
    Id chosen = 0;
    if (auto const found = m_sampler_indices.find(index); found != m_sampler_indices.end()) {
        chosen = found->second;
    } else {
        chosen = clamped_index(index, static_cast<int>(elements));
        m_sampler_indices.emplace(index, chosen);
    }
    for (std::size_t i = 0; i < count; ++i) {
        SamplerPick pick;
        pick.index = chosen;
        for (std::size_t element = 0; element < elements && element * count + i < all.size(); ++element)
            pick.options.push_back(all[element * count + i]);
        picks.push_back(std::move(pick));
    }
    return picks;
}

// `emit` is given every sampler as a pointer. Where one is a choice, the
// choosing is done here, by a switch with `emit` in each of its cases.
Id Generator::with_samplers(std::vector<SamplerPick>& picks, Type const& result, std::function<Id(std::vector<Id> const&)> const& emit)
{
    bool const has_value = !result.is_void() && scalar_count(result, 1) > 0;
    if (failed())
        return has_value ? null_of(result) : 0;
    std::size_t chosen = picks.size();
    for (std::size_t i = 0; i < picks.size() && chosen == picks.size(); ++i) {
        if (picks[i].index)
            chosen = i;
    }
    if (chosen == picks.size()) {
        std::vector<Id> pointers;
        for (SamplerPick const& pick : picks)
            pointers.push_back(pick.pointer);
        return emit(pointers);
    }
    SamplerPick const pick = picks[chosen];
    if (pick.options.empty())
        return has_value ? null_of(result) : 0;
    Id const kept = has_value ? m.local_variable(type_id(result)) : 0;
    Id const merge = m.fresh_id();
    std::vector<Id> labels;
    for (std::size_t i = 0; i < pick.options.size(); ++i)
        labels.push_back(m.fresh_id());
    // The index is already held inside the elements; the last case takes
    // whatever is left.
    std::vector<std::uint32_t> operands { pick.index, labels.back() };
    for (std::size_t i = 0; i + 1 < labels.size(); ++i) {
        operands.push_back(static_cast<std::uint32_t>(i));
        operands.push_back(labels[i]);
    }
    m.emit(Op::SelectionMerge, { merge, 0 });
    m.emit(Op::Switch, operands);
    m_terminated = true;
    for (std::size_t i = 0; i < labels.size(); ++i) {
        begin_block(labels[i]);
        picks[chosen] = pick.options[i];
        Id const value = with_samplers(picks, result, emit);
        ensure_open();
        if (kept && value)
            m.store(kept, value);
        branch(merge);
    }
    picks[chosen] = pick;
    begin_block(merge);
    return kept ? m.load(type_id(result), kept) : 0;
}

Id Generator::call(Expr const* expr)
{
    Function const* function = expr->function;
    Id const id = m_function_ids[static_cast<std::size_t>(function->index)];
    bool const has_value = !function->result.is_void();
    if (!id)
        return has_value ? null_of(function->result) : 0;
    struct Out {
        Place place;
        Id kept;
        Type type;
    };
    std::vector<Out> outs;
    std::vector<std::uint32_t> operands { id };
    std::vector<SamplerPick> picks;
    std::vector<std::size_t> pick_slots;
    for (std::size_t i = 0; i < expr->args.size(); ++i) {
        Variable const* parameter = function->parameters[i];
        Expr const* arg = expr->args[i];
        Type const& type = parameter->type;
        if (parameter->direction != Direction::In) {
            // Copied in before the call and out after it.
            Out out { place_of(arg), m.local_variable(type_id(type)), type };
            m.store(out.kept, parameter->direction == Direction::InOut ? load(out.place) : null_of(type));
            operands.push_back(out.kept);
            outs.push_back(std::move(out));
            continue;
        }
        if (scalar_count(type, 1) > 0)
            operands.push_back(rvalue(arg));
        if (contains_sampler(type)) {
            for (SamplerPick& pick : picks_of(arg)) {
                pick_slots.push_back(operands.size());
                operands.push_back(0);
                picks.push_back(std::move(pick));
            }
        }
    }
    Id const result_type = type_id(function->result);
    Id const result = with_samplers(picks, function->result, [&](std::vector<Id> const& pointers) {
        for (std::size_t i = 0; i < pointers.size(); ++i)
            operands[pick_slots[i]] = pointers[i];
        return m.emit(Op::FunctionCall, result_type, operands);
    });
    for (Out const& out : outs)
        store(out.place, m.load(type_id(out.type), out.kept));
    return has_value ? result : 0;
}

Id Generator::builtin(Expr const* expr)
{
    BuiltinFunction const& function = *expr->builtin;
    Type const& type = expr->type;
    Id const type_number = type_id(type);
    if (function.op == BuiltinOp::Texture || function.op == BuiltinOp::TexelFetch || function.op == BuiltinOp::TextureSize) {
        std::vector<SamplerPick> picks = picks_of(expr->args[0]);
        std::vector<Id> args;
        for (std::size_t i = 1; i < expr->args.size(); ++i)
            args.push_back(rvalue(expr->args[i]));
        if (picks.size() != 1)
            return null_of(type);
        return with_samplers(picks, type, [&](std::vector<Id> const& pointers) { return texture(expr, pointers[0], args); });
    }
    Type const& a_type = expr->args[0]->type;
    Id const a = rvalue(expr->args[0]);
    Id b = 0;
    Id c = 0;
    Place out;
    if (function.out_parameter == 1) {
        out = place_of(expr->args[1]);
    } else {
        if (expr->args.size() > 1)
            b = rvalue(expr->args[1]);
        if (expr->args.size() > 2)
            c = rvalue(expr->args[2]);
    }
    Base const base = a_type.base;
    Id const boolean = m.type_bool();
    auto const compare = [&](Op for_float, Op for_int, Op for_uint, Op for_bool) -> Id {
        Op const code = base == Base::Float ? for_float : base == Base::Int ? for_int
            : base == Base::UInt                                            ? for_uint
                                                                            : for_bool;
        return m.emit(code, type_number, { a, b });
    };
    switch (function.op) {
    case BuiltinOp::Radians:
        return ext(std450::Radians, type_number, { a });
    case BuiltinOp::Degrees:
        return ext(std450::Degrees, type_number, { a });
    case BuiltinOp::Sin:
        return ext(std450::Sin, type_number, { a });
    case BuiltinOp::Cos:
        return ext(std450::Cos, type_number, { a });
    case BuiltinOp::Tan:
        return ext(std450::Tan, type_number, { a });
    case BuiltinOp::Asin:
        return ext(std450::Asin, type_number, { a });
    case BuiltinOp::Acos:
        return ext(std450::Acos, type_number, { a });
    case BuiltinOp::Atan:
        return ext(std450::Atan, type_number, { a });
    case BuiltinOp::Atan2:
        return ext(std450::Atan2, type_number, { a, b });
    case BuiltinOp::Sinh:
        return ext(std450::Sinh, type_number, { a });
    case BuiltinOp::Cosh:
        return ext(std450::Cosh, type_number, { a });
    case BuiltinOp::Tanh:
        return ext(std450::Tanh, type_number, { a });
    case BuiltinOp::Asinh:
        return ext(std450::Asinh, type_number, { a });
    case BuiltinOp::Acosh:
        return ext(std450::Acosh, type_number, { a });
    case BuiltinOp::Atanh:
        return ext(std450::Atanh, type_number, { a });
    case BuiltinOp::Pow:
        return ext(std450::Pow, type_number, { a, b });
    case BuiltinOp::Exp:
        return ext(std450::Exp, type_number, { a });
    case BuiltinOp::Log:
        return ext(std450::Log, type_number, { a });
    case BuiltinOp::Exp2:
        return ext(std450::Exp2, type_number, { a });
    case BuiltinOp::Log2:
        return ext(std450::Log2, type_number, { a });
    case BuiltinOp::Sqrt:
        return ext(std450::Sqrt, type_number, { a });
    case BuiltinOp::InverseSqrt:
        return ext(std450::InverseSqrt, type_number, { a });
    case BuiltinOp::Abs:
        return ext(base == Base::Float ? std450::FAbs : std450::SAbs, type_number, { a });
    case BuiltinOp::Sign:
        return ext(base == Base::Float ? std450::FSign : std450::SSign, type_number, { a });
    case BuiltinOp::Floor:
        return ext(std450::Floor, type_number, { a });
    case BuiltinOp::Trunc:
        return ext(std450::Trunc, type_number, { a });
    case BuiltinOp::Round:
        return ext(std450::Round, type_number, { a });
    case BuiltinOp::RoundEven:
        return ext(std450::RoundEven, type_number, { a });
    case BuiltinOp::Ceil:
        return ext(std450::Ceil, type_number, { a });
    case BuiltinOp::Fract:
        return ext(std450::Fract, type_number, { a });
    case BuiltinOp::Mod:
        return m.emit(Op::FMod, type_number, { a, widen(b, expr->args[1]->type, type) });
    case BuiltinOp::Modf: {
        std::vector<Id> const members { type_number, type_number };
        Id const both = ext(std450::ModfStruct, m.type_struct(members), { a });
        store(out, m.emit(Op::CompositeExtract, type_number, { both, 1 }));
        return m.emit(Op::CompositeExtract, type_number, { both, 0 });
    }
    case BuiltinOp::Min:
        return ext(base == Base::Float ? std450::FMin : base == Base::Int ? std450::SMin
                                                                          : std450::UMin,
            type_number, { a, widen(b, expr->args[1]->type, type) });
    case BuiltinOp::Max:
        return ext(base == Base::Float ? std450::FMax : base == Base::Int ? std450::SMax
                                                                          : std450::UMax,
            type_number, { a, widen(b, expr->args[1]->type, type) });
    case BuiltinOp::Clamp:
        return ext(base == Base::Float ? std450::FClamp : base == Base::Int ? std450::SClamp
                                                                            : std450::UClamp,
            type_number, { a, widen(b, expr->args[1]->type, type), widen(c, expr->args[2]->type, type) });
    case BuiltinOp::Mix:
        if (expr->args[2]->type.base == Base::Bool)
            return m.emit(Op::Select, type_number, { c, b, a });
        return ext(std450::FMix, type_number, { a, b, widen(c, expr->args[2]->type, type) });
    case BuiltinOp::Step:
        return ext(std450::Step, type_number, { widen(a, a_type, type), b });
    case BuiltinOp::SmoothStep:
        return ext(std450::SmoothStep, type_number, { widen(a, a_type, type), widen(b, expr->args[1]->type, type), c });
    case BuiltinOp::IsNan:
        return m.emit(Op::IsNan, type_number, { a });
    case BuiltinOp::IsInf:
        return m.emit(Op::IsInf, type_number, { a });
    case BuiltinOp::FloatBitsToInt:
    case BuiltinOp::FloatBitsToUint:
    case BuiltinOp::IntBitsToFloat:
    case BuiltinOp::UintBitsToFloat:
        return m.emit(Op::Bitcast, type_number, { a });
    case BuiltinOp::PackSnorm2x16:
        return ext(std450::PackSnorm2x16, type_number, { a });
    case BuiltinOp::UnpackSnorm2x16:
        return ext(std450::UnpackSnorm2x16, type_number, { a });
    case BuiltinOp::PackUnorm2x16:
        return ext(std450::PackUnorm2x16, type_number, { a });
    case BuiltinOp::UnpackUnorm2x16:
        return ext(std450::UnpackUnorm2x16, type_number, { a });
    case BuiltinOp::PackHalf2x16:
        return ext(std450::PackHalf2x16, type_number, { a });
    case BuiltinOp::UnpackHalf2x16:
        return ext(std450::UnpackHalf2x16, type_number, { a });
    case BuiltinOp::Length:
        return ext(std450::Length, type_number, { a });
    case BuiltinOp::Distance:
        return ext(std450::Distance, type_number, { a, b });
    case BuiltinOp::Dot:
        return m.emit(a_type.is_scalar() ? Op::FMul : Op::Dot, type_number, { a, b });
    case BuiltinOp::Cross:
        return ext(std450::Cross, type_number, { a, b });
    case BuiltinOp::Normalize:
        return ext(std450::Normalize, type_number, { a });
    case BuiltinOp::FaceForward:
        return ext(std450::FaceForward, type_number, { a, b, c });
    case BuiltinOp::Reflect:
        return ext(std450::Reflect, type_number, { a, b });
    case BuiltinOp::Refract:
        return ext(std450::Refract, type_number, { a, b, c });
    case BuiltinOp::MatrixCompMult: {
        Id const column = numeric_id(Base::Float, type.rows, 1);
        std::vector<Id> const lefts = columns_of(a, type);
        std::vector<Id> const rights = columns_of(b, type);
        std::vector<std::uint32_t> columns;
        for (std::size_t i = 0; i < lefts.size(); ++i)
            columns.push_back(m.emit(Op::FMul, column, { lefts[i], rights[i] }));
        return m.emit(Op::CompositeConstruct, type_number, columns);
    }
    case BuiltinOp::OuterProduct:
        return m.emit(Op::OuterProduct, type_number, { a, b });
    case BuiltinOp::Transpose:
        return m.emit(Op::Transpose, type_number, { a });
    case BuiltinOp::Determinant:
        return ext(std450::Determinant, type_number, { a });
    case BuiltinOp::Inverse:
        return ext(std450::MatrixInverse, type_number, { a });
    case BuiltinOp::LessThan:
        return compare(Op::FOrdLessThan, Op::SLessThan, Op::ULessThan, Op::ULessThan);
    case BuiltinOp::LessThanEqual:
        return compare(Op::FOrdLessThanEqual, Op::SLessThanEqual, Op::ULessThanEqual, Op::ULessThanEqual);
    case BuiltinOp::GreaterThan:
        return compare(Op::FOrdGreaterThan, Op::SGreaterThan, Op::UGreaterThan, Op::UGreaterThan);
    case BuiltinOp::GreaterThanEqual:
        return compare(Op::FOrdGreaterThanEqual, Op::SGreaterThanEqual, Op::UGreaterThanEqual, Op::UGreaterThanEqual);
    case BuiltinOp::Equal:
        return compare(Op::FOrdEqual, Op::IEqual, Op::IEqual, Op::LogicalEqual);
    case BuiltinOp::NotEqual:
        return compare(Op::FUnordNotEqual, Op::INotEqual, Op::INotEqual, Op::LogicalNotEqual);
    case BuiltinOp::Any:
        return m.emit(Op::Any, boolean, { a });
    case BuiltinOp::All:
        return m.emit(Op::All, boolean, { a });
    case BuiltinOp::Not:
        return m.emit(Op::LogicalNot, type_number, { a });
    case BuiltinOp::DFdx:
        return m.emit(Op::DPdx, type_number, { a });
    case BuiltinOp::DFdy:
        return m.emit(Op::DPdy, type_number, { a });
    case BuiltinOp::Fwidth:
        return m.emit(Op::Fwidth, type_number, { a });
    default:
        return null_of(type);
    }
}

// A texture read through the sampler `sampler` points at. `args` are the
// call's arguments after the sampler, worked out already.
Id Generator::texture(Expr const* expr, Id sampler, std::vector<Id> const& args)
{
    BuiltinFunction const& function = *expr->builtin;
    SamplerKind const kind = function.parameters[0].sampler;
    Id const result = type_id(expr->type);
    Id const float_type = m.type_float();
    Id const int_type = m.type_int(true);
    Id const sampled = m.load(sampled_id(kind), sampler);
    if (function.op == BuiltinOp::TextureSize) {
        m.capability(spirv::Capability::ImageQuery);
        Id const image = m.emit(Op::Image, image_id(kind), { sampled });
        return m.emit(Op::ImageQuerySizeLod, result, { image, args[0] });
    }
    if (function.op == BuiltinOp::TexelFetch) {
        // A texel outside the picture is not read: the level and the
        // coordinate are held inside what the texture has.
        m.capability(spirv::Capability::ImageQuery);
        Type const coordinate_type = function.parameters[1];
        Id const coordinate_number = type_id(coordinate_type);
        Id const image = m.emit(Op::Image, image_id(kind), { sampled });
        Id const levels = m.emit(Op::ImageQueryLevels, int_type, { image });
        Id const last_level = m.emit(Op::ISub, int_type, { levels, int_constant(1) });
        Id const level = ext(std450::SClamp, int_type, { args[1], int_constant(0), last_level });
        Id coordinate = args[0];
        if (function.flags & TextureOffset) {
            Id offset = args[2];
            Type const& offset_type = function.parameters[3];
            if (offset_type.rows != coordinate_type.rows) {
                Id const x = m.emit(Op::CompositeExtract, int_type, { offset, 0 });
                Id const y = m.emit(Op::CompositeExtract, int_type, { offset, 1 });
                offset = m.emit(Op::CompositeConstruct, coordinate_number, { x, y, int_constant(0) });
            }
            coordinate = m.emit(Op::IAdd, coordinate_number, { coordinate, offset });
        }
        Id const size = m.emit(Op::ImageQuerySizeLod, coordinate_number, { image, level });
        Id const last = m.emit(Op::ISub, coordinate_number, { size, splat(coordinate_type, int_constant(1)) });
        coordinate = ext(std450::SClamp, coordinate_number, { coordinate, m.constant_null(coordinate_number), last });
        return m.emit(Op::ImageFetch, result, { image, coordinate, image_lod, level });
    }
    bool const shadow = kind == SamplerKind::Shadow2D || kind == SamplerKind::ShadowCube || kind == SamplerKind::Shadow2DArray;
    bool const two = kind == SamplerKind::Float2D || kind == SamplerKind::Int2D || kind == SamplerKind::UInt2D || kind == SamplerKind::Shadow2D;
    std::uint32_t const dimensions = two ? 2 : 3;
    Type const& given_type = function.parameters[1];
    Id const given = args[0];
    std::size_t next = 1;
    Id lod = 0;
    Id dx = 0;
    Id dy = 0;
    Id offset = 0;
    Id bias = 0;
    if (function.flags & TextureLod)
        lod = args[next++];
    if (function.flags & TextureGrad) {
        dx = args[next++];
        dy = args[next++];
    }
    if (function.flags & TextureOffset)
        offset = args[next++];
    if (function.flags & TextureBias)
        bias = args[next++];

    Id const coordinate_type = m.type_vector(float_type, dimensions);
    auto const first = [&](std::uint32_t count) -> Id {
        if (count == given_type.rows)
            return given;
        std::vector<std::uint32_t> operands { given, given };
        for (std::uint32_t i = 0; i < count; ++i)
            operands.push_back(i);
        return m.emit(Op::VectorShuffle, m.type_vector(float_type, count), operands);
    };
    Id coordinate = first(dimensions);
    Id reference = 0;
    if (function.flags & TextureProj) {
        // Divided by the last component here, so that every form is the
        // plain read after it.
        Id const q = m.emit(Op::CompositeExtract, float_type, { given, static_cast<std::uint32_t>(given_type.rows - 1) });
        std::vector<std::uint32_t> const parts(dimensions, q);
        coordinate = m.emit(Op::FDiv, coordinate_type, { coordinate, m.emit(Op::CompositeConstruct, coordinate_type, parts) });
        if (shadow)
            reference = m.emit(Op::FDiv, float_type, { m.emit(Op::CompositeExtract, float_type, { given, 2 }), q });
    } else if (shadow) {
        reference = m.emit(Op::CompositeExtract, float_type, { given, static_cast<std::uint32_t>(given_type.rows - 1) });
    }
    // Only a fragment shader has a level of its own to read at.
    bool const explicit_level = lod || dx || m_shader.m_stage == Stage::Vertex;
    std::vector<std::uint32_t> operands { sampled, coordinate };
    if (shadow)
        operands.push_back(reference);
    std::uint32_t mask = 0;
    std::vector<Id> extras;
    if (bias && !explicit_level) {
        mask |= image_bias;
        extras.push_back(bias);
    }
    if (explicit_level) {
        if (dx) {
            mask |= image_grad;
            extras.push_back(dx);
            extras.push_back(dy);
        } else {
            mask |= image_lod;
            extras.insert(extras.begin(), lod ? lod : m.constant_float(0.0f));
        }
    }
    if (offset) {
        mask |= image_const_offset;
        extras.push_back(offset);
    }
    if (mask) {
        operands.push_back(mask);
        operands.insert(operands.end(), extras.begin(), extras.end());
    }
    Op const code = shadow ? (explicit_level ? Op::ImageSampleDrefExplicitLod : Op::ImageSampleDrefImplicitLod)
                           : (explicit_level ? Op::ImageSampleExplicitLod : Op::ImageSampleImplicitLod);
    return m.emit(code, result, operands);
}

}
