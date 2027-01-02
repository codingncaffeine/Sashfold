#pragma once

// What the platform's bridge asks of a page that no snapshot answers — where
// its text is laid out, in which style, and the actions of an assistive tool
// — as plain data: a page on a thread of this process is asked through its
// Tree (Bridge, a11y/Tree.h), one in another process by message
// (Copy, a11y/Copy.h).

#include "a11y/Semantics.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::a11y {

class Tree;
struct Snapshot;
struct Event;

struct Question {
    enum class Kind : std::uint8_t {
        // Nothing but that it was done comes back.
        Focus,
        Act, // `text`: one of the node's actions
        SetValue, // `text`
        Select, // from, to: of its text
        // Of the text leaves in `runs`:
        Lines, // the boxes each is laid out in
        Bounds, // the boxes of its characters from and to
        Point, // the character at x, y
        // Of the text leaf `node`:
        Style,
    };
    // A text leaf, and the characters asked about (UTF-16 code units).
    struct Run {
        std::uint64_t node = 0;
        std::uint32_t from = 0;
        std::uint32_t to = 0;
        template<typename Wire> void fields(Wire& wire) { wire(node, from, to); }
    };
    Kind kind = Kind::Focus;
    std::uint64_t node = 0;
    std::string text = {};
    std::uint32_t from = 0;
    std::uint32_t to = 0;
    float x = 0; // page coordinates
    float y = 0;
    std::vector<Run> runs = {};
    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(kind, Kind::Style);
        wire(node, text, from, to, x, y, runs);
    }
};

struct Reply {
    struct Box {
        std::uint32_t run = 0; // which of the question's it is of
        std::uint32_t from = 0;
        std::uint32_t to = 0;
        float x = 0;
        float y = 0;
        float width = 0;
        float height = 0;
        template<typename Wire> void fields(Wire& wire) { wire(run, from, to, x, y, width, height); }
    };
    struct Said {
        std::string name;
        std::string value;
        template<typename Wire> void fields(Wire& wire) { wire(name, value); }
    };
    std::vector<Box> boxes; // Lines and Bounds; for Point the one it is in, as the character alone
    std::vector<Said> style;
    template<typename Wire> void fields(Wire& wire) { wire(boxes, style); }
};

// The page's thread: what its tree answers.
Reply answered(Tree& tree, Question const& question);

// A page's tree as the platform's bridge has it, on any thread.
class PageEnd {
public:
    virtual ~PageEnd() = default;
    virtual std::shared_ptr<Snapshot const> snapshot() const = 0;
    virtual std::vector<Event> take_events() = 0;
    // `done` is called on some other thread, or never when the page goes
    // first. False when it is gone already.
    virtual bool ask(Question question, std::function<void(Reply)> done) = 0;
};

}
