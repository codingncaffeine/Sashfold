#pragma once

// A tab's joint session history (HTML §7.4.1): for the page's own navigable
// and for each frame's, the places it has been, every place with the step of
// the whole tab's history it was reached at. What the tab shows at a step is,
// for each navigable, the last place it reached by then. The host keeps one
// for a tab through all of its documents (HostHooks::session_history); a page
// without a host keeps its own.

#include "net/Url.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::net {
struct PostedForm;
}

namespace sashfold::bindings {

struct FrameDocument;
struct SerializedMessage;
struct NavigableHistory;

// HTML's document state: what makes the document of a place, or makes it
// again once it is gone. Two places with one of these are one document's.
struct HistoryDocument {
    // The document itself, for one that was never fetched (srcdoc,
    // about:blank, a javascript: URL's); null for one fetched by its address.
    std::shared_ptr<FrameDocument const> made;
    std::shared_ptr<net::PostedForm const> post; // the form it answered
    // The histories of the frames inside it, by the order they were made in.
    std::vector<std::shared_ptr<NavigableHistory>> nested;
};

// A session history entry.
struct HistoryPlace {
    int step = 0;
    net::Url url;
    std::shared_ptr<HistoryDocument> document;
    std::shared_ptr<SerializedMessage const> state; // history.state; null for none
    bool manual_scroll = false; // history.scrollRestoration is "manual"
    std::optional<std::pair<int, int>> scroll; // where it was left, once it has been
    bool initial_blank = false; // a frame's first about:blank document's
};

struct NavigableHistory {
    std::string name; // of the frame, when it was made
    std::size_t order = 0; // among the frames its document made
    bool taken = false; // a frame there now has it
    std::vector<std::shared_ptr<HistoryPlace>> places; // by step
    std::shared_ptr<HistoryPlace> current;

    // The place it is at when the tab is at `step`.
    std::shared_ptr<HistoryPlace> at(int step) const;
};

class SessionHistory {
public:
    explicit SessionHistory(net::Url first);

    NavigableHistory top;

    int step() const { return m_step; }
    // Every step something was reached at, in order.
    std::vector<int> steps() const;
    int length() const { return static_cast<int>(steps().size()); }
    // The step `delta` away from this one, if there is one.
    std::optional<int> step_away(int delta) const { return step_away(delta, m_step); }
    std::optional<int> step_away(int delta, int from) const;
    // Whether the page's document at `step` is the one it shows now.
    bool same_page(int step) const;

    // A new place of a navigable after this one: what lay ahead is dropped,
    // in every navigable.
    void add(NavigableHistory& navigable, std::shared_ptr<HistoryPlace> place);
    // In the place of the navigable's own.
    void put(NavigableHistory& navigable, std::shared_ptr<HistoryPlace> place);
    void go_to(int step) { m_step = step; }
    // A frame is gone and its places with it: the tab is at the last step
    // left before the one it was at.
    void settle();

private:
    int m_step = 0;
};

}
