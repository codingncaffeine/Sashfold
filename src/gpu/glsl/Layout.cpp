#include "gpu/glsl/Layout.h"

#include <algorithm>

namespace sashfold::gpu::glsl {

namespace {

int round_up(int value, int to) { return (value + to - 1) / to * to; }

// One element of the type, arrays aside.
Std140 element_layout(Type const& type, bool row_major)
{
    Std140 layout;
    if (type.base == Base::Struct) {
        int align = 16;
        int end = 0;
        bool any = false;
        for (Field const& field : type.structure->fields) {
            Std140 const part = std140(field.type, row_major);
            if (part.size == 0)
                continue;
            any = true;
            align = std::max(align, part.align);
            end = round_up(end, part.align) + part.size;
        }
        layout.align = align;
        layout.size = any ? round_up(end, align) : 0;
        return layout;
    }
    if (type.base == Base::Sampler || type.base == Base::Void) {
        layout.size = 0;
        return layout;
    }
    if (type.columns > 1) {
        // A matrix is an array of its columns, or of its rows.
        int const vectors = row_major ? type.rows : type.columns;
        layout.align = 16;
        layout.size = vectors * 16;
        return layout;
    }
    if (type.rows == 1) {
        layout.align = 4;
        layout.size = 4;
    } else if (type.rows == 2) {
        layout.align = 8;
        layout.size = 8;
    } else {
        layout.align = 16;
        layout.size = type.rows == 3 ? 12 : 16;
    }
    return layout;
}

}

Std140 std140(Type const& type, bool row_major)
{
    Std140 layout = element_layout(type.element(), row_major);
    if (!type.is_array() || layout.size == 0)
        return layout;
    layout.align = round_up(layout.align, 16);
    layout.stride = round_up(layout.size, layout.align);
    layout.size = layout.stride * type.array;
    return layout;
}

std::vector<int> std140_offsets(Structure const& structure, bool row_major, bool is_block)
{
    std::vector<int> offsets;
    int end = 0;
    for (Field const& field : structure.fields) {
        Std140 const part = std140(field.type, is_block ? field.row_major : row_major);
        if (part.size == 0) {
            offsets.push_back(-1);
            continue;
        }
        end = round_up(end, part.align);
        offsets.push_back(end);
        end += part.size;
    }
    return offsets;
}

void leaves_of(std::string const& name, Type const& type, bool row_major, int offset, int& samplers, std::vector<Leaf>& out)
{
    if (type.base == Base::Struct) {
        Type const one = type.element();
        Std140 const layout = std140(type, row_major);
        std::vector<int> const offsets = std140_offsets(*type.structure, row_major, false);
        int const count = type.is_array() ? type.array : 1;
        for (int element = 0; element < count && out.size() <= most_leaves; ++element) {
            std::string const prefix = type.is_array() ? name + "[" + std::to_string(element) + "]" : name;
            int const start = offset < 0 ? -1 : offset + element * layout.stride;
            for (std::size_t i = 0; i < one.structure->fields.size(); ++i) {
                Field const& field = one.structure->fields[i];
                leaves_of(prefix + "." + field.name, field.type, row_major, offsets[i] < 0 || start < 0 ? -1 : start + offsets[i], samplers, out);
            }
        }
        return;
    }
    Leaf leaf;
    leaf.name = type.is_array() ? name + "[0]" : name;
    leaf.type = type;
    if (type.base == Base::Sampler) {
        leaf.sampler = samplers;
        samplers += type.is_array() ? type.array : 1;
    } else {
        Std140 const layout = std140(type, row_major);
        leaf.offset = offset;
        leaf.array_stride = layout.stride;
        leaf.matrix_stride = type.columns > 1 ? 16 : 0;
        leaf.row_major = type.columns > 1 && row_major;
    }
    out.push_back(std::move(leaf));
}

bool fits_in_vectors(std::vector<Leaf> const& leaves, int vectors)
{
    // Each leaf as so many rows of so many components.
    struct Rows {
        int components;
        long long rows;
    };
    std::vector<Rows> all;
    for (Leaf const& leaf : leaves) {
        Type const& type = leaf.type;
        Rows rows;
        if (type.columns > 1) {
            // A mat2 takes two whole rows; the others a row of their own
            // width for each column.
            rows.components = type.columns == 2 && type.rows == 2 ? 4 : type.rows;
            rows.rows = type.columns;
        } else {
            rows.components = type.rows;
            rows.rows = 1;
        }
        rows.rows *= type.is_array() ? type.array : 1;
        all.push_back(rows);
    }
    std::stable_sort(all.begin(), all.end(), [](Rows const& a, Rows const& b) {
        return a.components != b.components ? a.components > b.components : a.rows > b.rows;
    });
    long long const max_rows = vectors;
    long long top = 0;
    long long three_rows = 0;
    for (Rows const& rows : all) {
        if (rows.components == 4)
            top += rows.rows;
        else if (rows.components == 3)
            three_rows += rows.rows;
    }
    if (top + three_rows > max_rows)
        return false;
    // Rows of two go in the first two columns below those, and when those
    // are used up in the last two columns from the bottom.
    long long const two_available = max_rows - (top + three_rows);
    long long left_in_01 = two_available;
    long long left_in_23 = two_available;
    for (Rows const& rows : all) {
        if (rows.components != 2)
            continue;
        if (rows.rows <= left_in_01)
            left_in_01 -= rows.rows;
        else if (rows.rows <= left_in_23)
            left_in_23 -= rows.rows;
        else
            return false;
    }
    long long const used_01 = two_available - left_in_01;
    long long const used_23 = two_available - left_in_23;
    // What is left for the single components is one free run in each
    // column: columns 0 and 1 below the pairs put there, column 2 above the
    // pairs put at the bottom, column 3 that and beside the rows of three.
    long long runs[4] = { two_available - used_01, two_available - used_01, two_available - used_23, two_available - used_23 + three_rows };
    for (Rows const& rows : all) {
        if (rows.components != 1)
            continue;
        // The smallest run that takes it.
        long long* best = nullptr;
        for (long long& run : runs) {
            if (run >= rows.rows && (!best || run < *best))
                best = &run;
        }
        if (!best)
            return false;
        *best -= rows.rows;
    }
    return true;
}

}
