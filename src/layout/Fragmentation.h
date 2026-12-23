#pragma once

// Block fragmentation one fragmentainer at a time (css-break-3, css-multicol-1):
// a multi-column container lays its content out column by column, and each
// box that a column ends inside makes a piece of itself for that column and a
// break token that says where it goes on in the next one. The layout of the
// next column starts from that token.

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace sashfold::layout::fragmentation {

// What a box needs to go on in the next fragmentainer after one ended inside
// it. The items of a box's flow are its block children and the runs of lines
// between them, counted in flow order from 0.
struct BreakToken {
    // The item to resume at. Everything before it was placed earlier.
    std::size_t item = 0;
    // In a run of lines: the first line the next piece holds.
    std::size_t line = 0;
    // The item starts in the next fragmentainer whole: nothing of it was
    // placed yet.
    bool before = false;
    // Everything in the flow is placed; only the box's own height goes on.
    bool content_done = false;
    // How much of the box the pieces before took: of its content box, and of
    // its border box.
    float consumed_content = 0;
    float consumed = 0;
    // The number of the next piece (the first is 0).
    std::uint32_t index = 1;
    // The box's own block size is all used: its later pieces take no room
    // and hold only the content that overflows it.
    bool size_done = false;
    // The item of the parent's flow this token goes on.
    std::size_t owner = 0;
    // The tokens of the items that go on: the one broken inside at `item`,
    // and before it any box that ended in an earlier fragmentainer while
    // its content overflowed it, which goes on beside what follows it.
    std::vector<BreakToken> child;

    // A token for a box whose flow is all placed.
    static BreakToken done()
    {
        BreakToken token;
        token.item = std::numeric_limits<std::size_t>::max();
        token.content_done = true;
        return token;
    }
};

// The fragmentainer being laid out.
struct Column {
    float top = 0; // its top, on the page
    float end = 0; // its bottom
    // Whether anything was placed in it yet. Until something is, nothing
    // breaks before a box or line: what does not fit overflows the column, so
    // every column makes progress (css-break-3 §4.4).
    bool placed = false;
    // The least extra height that would have let one more line or box in:
    // what column balancing grows the height by.
    float shortage = std::numeric_limits<float>::infinity();
    void short_by(float amount)
    {
        if (amount > 0 && amount < shortage)
            shortage = amount;
    }
};

} // namespace sashfold::layout::fragmentation
