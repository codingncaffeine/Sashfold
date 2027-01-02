#pragma once

// A page's accessibility tree, as another process has it: the page's side
// says what has changed since it last did (Teller), and the window's keeps a
// copy for the platform's bridge (Copy).
//
// THE COPY BELIEVES NOTHING. The page's process is one that a site may have
// taken over, and the system's assistive tools read what it says. So what is
// said has to be a tree, every node once and under the parent it names; a
// node is known outside by a number that only this page's can have, which is
// neither another page's nor one of the browser's own controls'; and no text
// goes on that the system's bus would end the connection for.

#include "a11y/Asked.h"
#include "a11y/Tree.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace sashfold::a11y {

// A node, or an event, as its bytes say it. (The element it stands for is
// the page's own.)
struct NodeWords {
    NodeData is;
    template<typename Wire> void fields(Wire& wire);
};
struct EventWords {
    Event is;
    template<typename Wire> void fields(Wire& wire);
};

// Text that the system's bus takes, whatever it was (it ends the connection of
// whoever sends it something else).
void mend(std::string& text);

// What has changed, and what happened meanwhile.
struct Change {
    NodeId root = 0;
    std::uint64_t generation = 0;
    std::vector<NodeWords> nodes; // those that are new, or other than they were
    std::vector<NodeId> gone;
    std::vector<EventWords> events;
    template<typename Wire> void fields(Wire& wire) { wire(root, generation, nodes, gone, events); }
};

std::vector<std::uint8_t> encode(Change const& change);
// Nothing for bytes that are no such thing.
std::optional<Change> decode_change(std::vector<std::uint8_t> const& bytes);

class Teller {
public:
    // What of it is news; nothing when none of it is.
    std::optional<Change> news(PageEnd& page);

private:
    std::shared_ptr<Snapshot const> m_told;
};

class Copy final : public PageEnd {
public:
    // `page`: the number that its nodes' begin with (1 to 2^29 - 1).
    // `send` takes a question to the page's side, by any thread.
    Copy(std::uint64_t page, std::function<void(std::uint64_t number, Question const&)> send);

    // False for what makes no tree: the copy is as it was.
    bool take(Change change);
    // What the page answered to the question of that number.
    void take_reply(std::uint64_t number, Reply reply);
    // The page is gone: what was asked of it is never answered.
    void end();

    std::shared_ptr<Snapshot const> snapshot() const override;
    std::vector<Event> take_events() override;
    bool ask(Question question, std::function<void(Reply)> done) override;

    // A page's own number for a node, and the one it is known by here.
    static constexpr int page_bits = 32;

private:
    std::uint64_t const m_page;
    std::function<void(std::uint64_t, Question const&)> const m_send;
    mutable std::mutex m_mutex;
    std::shared_ptr<Snapshot const> m_snapshot;
    std::vector<Event> m_events;
    std::map<std::uint64_t, std::function<void(Reply)>> m_asked;
    std::uint64_t m_last = 0;
    bool m_over = false;
};

}
