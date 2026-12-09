#include "Test.h"

#include "layout/Box.h"

#include <utility>

// The boxes layout builds share what they hold: a kept box is reused by
// reference, moving one changes its link, and changing one copies it only
// when it is shared.

using namespace sashfold::layout;

namespace {

Box leaf(float x, float y, float w, float h)
{
    Box box;
    box.x = x;
    box.y = y;
    box.width = w;
    box.height = h;
    TextRun run;
    run.x = x;
    run.baseline_y = y + h;
    run.text = U"word";
    box.runs.push_back(run);
    return box;
}

}

int main()
{
    // A move is put on the box when it is read, everything in it moving too.
    {
        Box parent = leaf(10, 20, 100, 50);
        parent.children.push_back(leaf(15, 25, 10, 10));
        BoxLink link(std::move(parent));
        link.shift(5, 7);
        CHECK_EQ(link->x, 15.0f);
        CHECK_EQ(link->y, 27.0f);
        CHECK_EQ(link->runs[0].x, 15.0f);
        CHECK_EQ(link->runs[0].baseline_y, 77.0f);
        CHECK_EQ(link->children[0].x, 20.0f);
        CHECK_EQ(link->children[0].y, 32.0f);
        CHECK_EQ(link->children[0].runs[0].baseline_y, 42.0f);
    }
    // Shared with a kept result: moving and changing leave the kept one as
    // it was, and its children stay shared, not copied.
    {
        Box parent = leaf(0, 0, 100, 100);
        parent.children.push_back(leaf(1, 2, 3, 4));
        BoxLink kept(std::move(parent));
        BoxLink placed = kept;
        Box const* const grandchild_before = &kept.laid().children.links()[0].laid();
        std::uint64_t const copied = t_boxes_copied;
        placed.shift(10, 0);
        CHECK_EQ(placed->x, 10.0f);
        CHECK_EQ(kept->x, 0.0f);
        CHECK_EQ(t_boxes_copied, copied + 1);
        CHECK(&placed.laid().children.links()[0].laid() == grandchild_before);
        CHECK_EQ(placed->children[0].x, 11.0f);
        CHECK_EQ(kept->children[0].x, 1.0f);
        placed.edit().positioned = true;
        CHECK(!kept->positioned);
    }
    // A box held once is changed in place.
    {
        BoxLink only(leaf(0, 0, 1, 1));
        Box const* const before = &only.laid();
        std::uint64_t const copied = t_boxes_copied;
        only.shift(3, 3);
        only.edit().z_index = 4;
        CHECK(&only.laid() == before);
        CHECK_EQ(t_boxes_copied, copied);
        CHECK_EQ(only->x, 3.0f);
    }
    // The tree readers get adds the moves up on the way down, a box still
    // kept elsewhere copied and one held once moved out.
    {
        Box inner = leaf(1, 1, 2, 2);
        BoxLink kept(std::move(inner));
        Box middle = leaf(0, 0, 10, 10);
        middle.children.push_back(kept);
        middle.children.links()[0].shift(4, 0);
        Box root = leaf(0, 0, 50, 50);
        root.children.push_back(std::move(middle));
        root.children.links()[0].shift(0, 6);
        Fragment const tree = to_fragment(std::move(root));
        CHECK_EQ(tree.children.size(), std::size_t { 1 });
        CHECK_EQ(tree.children[0].y, 6.0f);
        CHECK_EQ(tree.children[0].children[0].x, 5.0f);
        CHECK_EQ(tree.children[0].children[0].y, 7.0f);
        CHECK_EQ(tree.children[0].children[0].runs[0].baseline_y, 9.0f);
        CHECK_EQ(kept->x, 1.0f);
        CHECK_EQ(kept->runs[0].text, std::u32string(U"word"));
    }
    return sashfold::test::report("box");
}
