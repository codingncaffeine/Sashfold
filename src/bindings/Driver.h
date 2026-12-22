#pragma once

// A reader's keyboard, pointer and wheel for a host that has no window of
// its own (the test runners): WebDriver's actions (§15.4 "Actions") carried
// out on a page as the window carries out a reader's — trusted events at
// the element the focus or the pointer is on, then what the key or the
// button does there when no listener canceled it: text typed into a field
// or an editing host, the caret moved, the focus taken, a control pressed.
//
// A page reaches it through bindings::Realm::install_automation, which the
// runner hands its "actions." commands to (InputDriver::command); the vendor
// half of testdriver.js that sends them is vendor_script(). A sequence asked
// for is carried out a tick at a time by step(), each tick in a task of its
// own between the page's tasks, and its promise settled when the last is done.

#include "bindings/Realm.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace sashfold::bindings {

class InputDriver {
public:
    struct Host {
        // The clock moved on by a tick's duration, in ms (a virtual clock
        // jumps; a real one waits).
        std::function<void(double)> wait;
        // The DOM position nearest a point of the viewport, for a press
        // that puts the caret in text; nothing when no text is laid out there.
        // `within`: only the text inside that element counts (an editing
        // host a press landed in).
        std::function<std::optional<std::pair<dom::Node*, std::uint32_t>>(float x, float y, dom::Node const* within)> caret_at;
    };

    InputDriver(Realm& realm, Host host);
    ~InputDriver();
    InputDriver(InputDriver const&) = delete;
    InputDriver& operator=(InputDriver const&) = delete;

    // An automation command of this driver's ("actions.run", "actions.keys",
    // "actions.element"): its answer, an empty string when all is well and
    // what was wrong otherwise. Nothing for a command that is not its own.
    std::optional<std::string> command(std::string_view command, dom::Node* node, std::string_view argument);

    // Whether a sequence waits to be carried out, or is under way.
    bool busy() const;
    // The next tick of the oldest sequence; the page's promise is settled
    // after its last. False when there was nothing to do.
    bool step();

    // The vendor's half of testdriver.js for these commands: action_sequence,
    // click and send_keys. It reads window.__sashfold_automation, which the
    // script that follows it takes away from the page.
    static std::string_view vendor_script();

private:
    struct Impl;
    Impl* m_impl;
};

}
