#include "bindings/Internal.h"

// Session history (HTML §7.4): the places a tab and its frames have been, a
// document going from one of its places to another (popstate, hashchange, the
// scroll put back), and history.back(), forward() and go() over all of them.

#include "bindings/SessionHistory.h"

#include <algorithm>
#include <functional>
#include <set>

namespace sashfold::bindings {

std::shared_ptr<HistoryPlace> NavigableHistory::at(int step) const
{
    std::shared_ptr<HistoryPlace> found;
    for (std::shared_ptr<HistoryPlace> const& place : places) {
        if (place->step <= step)
            found = place;
    }
    return found;
}

SessionHistory::SessionHistory(net::Url first)
{
    top.taken = true;
    top.current = std::make_shared<HistoryPlace>();
    top.current->url = std::move(first);
    top.current->document = std::make_shared<HistoryDocument>();
    top.places.push_back(top.current);
}

namespace {

// Every navigable's history from `from` down, each once.
void walk(NavigableHistory& from, std::set<NavigableHistory*>& seen, std::function<void(NavigableHistory&)> const& each)
{
    if (!seen.insert(&from).second)
        return;
    std::vector<std::shared_ptr<HistoryPlace>> const places = from.places;
    each(from);
    for (std::shared_ptr<HistoryPlace> const& place : places) {
        for (std::shared_ptr<NavigableHistory> const& inside : place->document->nested)
            walk(*inside, seen, each);
    }
}

void walk(NavigableHistory& from, std::function<void(NavigableHistory&)> const& each)
{
    std::set<NavigableHistory*> seen;
    walk(from, seen, each);
}

}

std::vector<int> SessionHistory::steps() const
{
    std::set<int> found;
    walk(const_cast<NavigableHistory&>(top), [&found](NavigableHistory& one) {
        for (std::shared_ptr<HistoryPlace> const& place : one.places)
            found.insert(place->step);
    });
    return { found.begin(), found.end() };
}

std::optional<int> SessionHistory::step_away(int delta, int from) const
{
    std::vector<int> const all = steps();
    auto const here = std::upper_bound(all.begin(), all.end(), from) - all.begin() - 1;
    auto const there = here + delta;
    if (there < 0 || there >= static_cast<std::ptrdiff_t>(all.size()))
        return std::nullopt;
    return all[static_cast<std::size_t>(there)];
}

bool SessionHistory::same_page(int step) const
{
    std::shared_ptr<HistoryPlace> const there = top.at(step);
    return there && top.current && there->document == top.current->document;
}

void SessionHistory::add(NavigableHistory& navigable, std::shared_ptr<HistoryPlace> place)
{
    walk(top, [this](NavigableHistory& one) {
        std::erase_if(one.places, [this](std::shared_ptr<HistoryPlace> const& ahead) { return ahead->step > m_step; });
    });
    place->step = ++m_step;
    navigable.current = place;
    navigable.places.push_back(std::move(place));
}

void SessionHistory::put(NavigableHistory& navigable, std::shared_ptr<HistoryPlace> place)
{
    place->step = navigable.current ? navigable.current->step : m_step;
    auto const there = std::find(navigable.places.begin(), navigable.places.end(), navigable.current);
    if (there != navigable.places.end())
        *there = place;
    else
        navigable.places.push_back(place);
    navigable.current = std::move(place);
}

void SessionHistory::settle()
{
    std::vector<int> const all = steps();
    auto const after = std::upper_bound(all.begin(), all.end(), m_step);
    if (after != all.begin())
        m_step = *(after - 1);
}

// --- A document's place in it -------------------------------------------------------------

namespace {

Realm::Internals& page_of(Realm::Internals& in)
{
    Realm::Internals* top = &in.main_world();
    while (top->parent_realm != nullptr)
        top = top->parent_realm;
    return *top;
}

void tell_host(Realm::Internals& in, HistoryChange change)
{
    Realm::Internals& page = page_of(in);
    if (page.hooks.history_changed)
        page.hooks.history_changed(page.url, change, page_of(in).session->step());
}

// history.state as the place has it: null for none.
void take_state(Realm::Internals& in, HistoryPlace const& place)
{
    in.history_state = js::Value {};
    if (!place.state)
        return;
    js::Interpreter::Roots const roots(in.interpreter);
    if (std::optional<Deserialized> const state = structured_deserialize(in, *place.state))
        in.history_state = state->value;
    else
        in.interpreter.clear_exception();
}

void keep_scroll(Realm::Internals& in)
{
    if (in.history_place && in.document && in.hooks.scroll_position)
        in.history_place->scroll = in.hooks.scroll_position(*in.document);
}

}

SessionHistory& session_of(Realm::Internals& in)
{
    Realm::Internals& page = page_of(in);
    if (!page.session) {
        page.session = page.hooks.session_history ? page.hooks.session_history : std::make_shared<SessionHistory>(page.url);
        page.history_place = page.session->top.current;
        page.scroll_owed = page.history_place->scroll.has_value() && !page.history_place->manual_scroll && page.hooks.scrolls_itself;
    }
    return *page.session;
}

NavigableHistory* navigable_history(Realm::Internals& asked)
{
    Realm::Internals& in = asked.main_world();
    if (in.parent_realm == nullptr)
        return &session_of(in).top;
    auto const found = in.parent_realm->navigables.find(in.frame_element);
    return found == in.parent_realm->navigables.end() ? nullptr : found->second.history.get();
}

void begin_page_history(Realm::Internals& in)
{
    session_of(in);
    take_state(in, *in.history_place);
}

bool Realm::Internals::history_too_busy()
{
    // As the engines that ship do: two hundred changes in ten seconds.
    double const at = now();
    if (history_changes == 0 || at - history_changes_since > 10000) {
        history_changes_since = at;
        history_changes = 0;
    }
    if (++history_changes == 201)
        console("warning", "The page changes its history too often: further changes are ignored for a while.");
    return history_changes > 200;
}

void change_history(Realm::Internals& asked, net::Url const& url, std::shared_ptr<SerializedMessage const> state, bool push, bool tell)
{
    Realm::Internals& in = asked.main_world();
    SessionHistory& session = session_of(in);
    NavigableHistory* const history = navigable_history(in);
    in.take_address(url);
    if (history == nullptr || !in.history_place)
        return;
    if (push)
        keep_scroll(in);
    // What a frame began with is in no place of its own.
    if (in.history_place->initial_blank)
        push = false;
    auto place = std::make_shared<HistoryPlace>(*in.history_place);
    place->url = url;
    place->state = std::move(state);
    if (push) {
        place->scroll.reset();
        session.add(*history, place);
    } else {
        session.put(*history, place);
    }
    in.history_place = std::move(place);
    if (!tell)
        return;
    HistoryChange const change = in.parent_realm != nullptr ? (push ? HistoryChange::FramePushed : HistoryChange::FrameReplaced)
                                                            : (push ? HistoryChange::Pushed : HistoryChange::Replaced);
    tell_host(in, change);
}

void fire_popstate(Realm::Internals& in)
{
    Realm::Internals::Entry const entry(in);
    js::Interpreter::Roots const roots(in.interpreter);
    EventObject* const event = in.new_event("PopStateEvent", "popstate", false, false);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->detail_value = in.history_state;
    in.dispatch(*event, in.window_proxy());
}

void queue_hashchange(Realm::Internals& in, std::string old_url, std::string new_url)
{
    in.post_task([&in, old_url = std::move(old_url), new_url = std::move(new_url)] {
        Realm::Internals::Entry const entry(in);
        js::Interpreter::Roots const roots(in.interpreter);
        EventObject* const event = in.new_event("HashChangeEvent", "hashchange", false, false);
        in.interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        // Rooted one at a time: making the second string can collect, and the
        // first would sit unrooted in a temporary.
        js::Value const old_value = in.interpreter.root(in.string(old_url));
        js::Value const new_value = in.interpreter.root(in.string(new_url));
        event->members = { old_value, new_value };
        in.dispatch(*event, in.window_proxy());
    });
}

namespace {

// HTML's "update document for history step application", for a document that
// is there already.
void show_place(Realm::Internals& in, std::shared_ptr<HistoryPlace> const& place)
{
    Realm::Internals::HostEntry const host(in.agent);
    net::Url const before = in.url;
    in.history_place = place;
    in.take_address(place->url);
    {
        js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
        take_state(in, *place);
    }
    fire_popstate(in);
    if (in.ended || in.discarded || in.history_place != place)
        return;
    if (!place->manual_scroll && place->scroll && in.hooks.scroll_to && in.document)
        in.hooks.scroll_to(*in.document, place->scroll->first, place->scroll->second);
    if (before.fragment.value_or("") != place->url.fragment.value_or(""))
        queue_hashchange(in, before.serialize(), place->url.serialize());
}

struct FrameMove {
    Realm::Internals* window = nullptr; // the one there now
    Realm::Internals* holder = nullptr;
    dom::Element* container = nullptr;
    std::shared_ptr<NavigableHistory> history;
    std::shared_ptr<HistoryPlace> place;
};

// The frames under `in` that are elsewhere at `step`: those that only go to
// another place of the document they show, and those that need another.
void find_moves(Realm::Internals& in, int step, std::vector<FrameMove>& within, std::vector<FrameMove>& across)
{
    for (ChildFrame const& child : in.child_frames) {
        auto const found = in.navigables.find(child.container);
        if (found == in.navigables.end() || !found->second.history || !child.realm)
            continue;
        std::shared_ptr<NavigableHistory> const& history = found->second.history;
        std::shared_ptr<HistoryPlace> const place = history->at(step);
        Realm::Internals& window = child.realm->internals();
        if (place && place != history->current) {
            FrameMove move { &window, &in, child.container, history, place };
            if (place->document != history->current->document) {
                across.push_back(std::move(move));
                continue;
            }
            within.push_back(std::move(move));
        }
        find_moves(window, step, within, across);
    }
}

}

bool go_to_step(Realm::Internals& page, int step)
{
    SessionHistory& session = session_of(page);
    std::shared_ptr<HistoryPlace> const top = session.top.at(step);
    if (!top || top->document != session.top.current->document)
        return false;
    std::vector<FrameMove> within;
    std::vector<FrameMove> across;
    find_moves(page, step, within, across);
    std::weak_ptr<bool> const here = page.alive;
    Realm::Internals::HostEntry const host(page.agent);
    for (FrameMove const& move : across) {
        if (move.holder->realm.frame_realm(*move.container) == &move.window->realm && !move.window->realm.may_leave(false))
            return true; // the reader stays
    }
    session.go_to(step);
    if (top != session.top.current) {
        keep_scroll(page);
        session.top.current = top;
        show_place(page, top);
    }
    // (A listener may have taken a frame away: only those still there.)
    for (std::vector<FrameMove> const* const moves : { &within, &across }) {
        for (FrameMove const& move : *moves) {
            if (here.expired() || move.holder->ended || move.holder->discarded || move.window->ended || move.window->discarded
                || move.holder->realm.frame_realm(*move.container) != &move.window->realm)
                continue;
            keep_scroll(*move.window);
            move.history->current = move.place;
            if (moves == &within)
                show_place(*move.window, move.place);
            else
                move.holder->open_place(*move.container, move.place);
        }
    }
    return true;
}

namespace {

// Whether every document that the tab shows at a step is there already.
bool within_documents(Realm::Internals& page, int step)
{
    SessionHistory& session = session_of(page);
    std::shared_ptr<HistoryPlace> const top = session.top.at(step);
    if (!top || top->document != session.top.current->document)
        return false;
    std::vector<FrameMove> within;
    std::vector<FrameMove> across;
    find_moves(page, step, within, across);
    return across.empty();
}

// The windows that a move of the tab takes elsewhere: a navigation of theirs
// that is still on its way ends.
void end_navigations(Realm::Internals& page, int step)
{
    std::vector<FrameMove> moves;
    find_moves(page, step, moves, moves);
    for (FrameMove const& move : moves)
        move.holder->frame_navigations.erase(move.container);
    SessionHistory& session = session_of(page);
    if (page.holder != nullptr && session.top.at(step) != session.top.current)
        page.holder->frame_navigations.erase(page.frame_element);
}

void move_page(Realm::Internals& page, int to)
{
    if (go_to_step(page, to) || page.holder == nullptr || !page.auxiliary)
        return;
    // Another document of the window's: its desk shows it there.
    std::shared_ptr<SessionHistory> const kept = page.session;
    std::shared_ptr<HistoryPlace> const place = kept->top.at(to);
    Realm::Internals& desk = *page.holder;
    dom::Element* const container = page.frame_element;
    Realm::Internals::HostEntry const host(page.agent);
    if (!place || !page.realm.may_leave(false) || desk.realm.frame_realm(*container) != &page.realm)
        return;
    keep_scroll(page);
    kept->go_to(to);
    kept->top.current = place;
    desk.open_place(*container, place);
}

// The next of the moves that wait. One that stays within the documents there
// is carried out alone; one that loads a document takes those after it along,
// as they would end its load.
void run_waiting_moves(Realm::Internals& page)
{
    SessionHistory& session = session_of(page);
    std::optional<int> to;
    int at = page.moves_from;
    while (!page.moves_waiting.empty()) {
        int const delta = page.moves_waiting.front();
        page.moves_waiting.erase(page.moves_waiting.begin());
        // (One that leads nowhere is passed over.)
        if (std::optional<int> const next = session.step_away(delta, at)) {
            to = next;
            at = *next;
        }
        if (!to)
            continue;
        if (!session.same_page(*to))
            page.moves_waiting.clear(); // (they go with the page that asked)
        else if (within_documents(page, *to))
            break;
    }
    page.moves_from = at;
    if (!page.moves_waiting.empty())
        page.post_task([&page] { run_waiting_moves(page); });
    if (to && *to != session.step())
        move_page(page, *to);
}

}

void traverse_history(Realm::Internals& source, int delta)
{
    // A document that is asked whether it may be left goes nowhere else.
    if (source.main_world().asked_to_leave)
        return;
    Realm::Internals& page = page_of(source);
    SessionHistory& session = session_of(page);
    int const from = page.moves_waiting.empty() ? session.step() : page.moves_from;
    if (std::optional<int> const step = page.moves_waiting.empty() ? session.step_away(delta) : std::nullopt) {
        // A sandboxed document moves only the windows it may navigate.
        std::vector<FrameMove> moves;
        std::shared_ptr<HistoryPlace> const top = session.top.at(*step);
        if (top && top->document == session.top.current->document)
            find_moves(page, *step, moves, moves);
        bool allowed = top == session.top.current || allowed_by_sandboxing(source, page);
        for (FrameMove const& move : moves)
            allowed = allowed && allowed_by_sandboxing(source, *move.window);
        if (!allowed) {
            source.console("info", "A sandboxed document may not move the history of the windows it is in.");
            return;
        }
        if (!page.hooks.traverse_history)
            end_navigations(page, *step);
    }
    // The host moves the whole tab, and tells this page what stays in it.
    if (page.hooks.traverse_history) {
        page.hooks.traverse_history(delta);
        return;
    }
    page.moves_from = from;
    page.moves_waiting.push_back(delta);
    if (page.moves_waiting.size() == 1)
        page.post_task([&page] { run_waiting_moves(page); });
}

// --- Frames -----------------------------------------------------------------------------

void begin_frame_history(Realm::Internals& in, dom::Element const& container)
{
    Realm::Internals::ChildNavigable& navigable = in.navigables[&container];
    if (navigable.auxiliary) {
        // A window's history is its own, not its opener's.
        navigable.history = std::shared_ptr<NavigableHistory>(navigable.auxiliary->session, &navigable.auxiliary->session->top);
        return;
    }
    SessionHistory& session = session_of(in);
    std::size_t const order = in.frames_made++;
    if (!in.history_place)
        return;
    for (std::shared_ptr<NavigableHistory> const& kept : in.history_place->document->nested) {
        // The frame that was here when the document was shown before.
        if (kept->taken || kept->order != order || kept->name != navigable.target_name)
            continue;
        kept->taken = true;
        navigable.history = kept;
        std::shared_ptr<HistoryPlace> const there = kept->at(session.step());
        if (there && !there->initial_blank) {
            kept->current = there;
            navigable.resume = there;
        }
        return;
    }
    auto made = std::make_shared<NavigableHistory>();
    made->name = navigable.target_name;
    made->order = order;
    made->taken = true;
    navigable.history = made;
    in.history_place->document->nested.push_back(std::move(made));
}

void end_frame_history(Realm::Internals& in, dom::Element const& container)
{
    auto const navigable = in.navigables.find(&container);
    if (navigable == in.navigables.end() || !navigable->second.history || navigable->second.auxiliary || !in.history_place || in.ended || in.discarded || in.page_unloading())
        return;
    SessionHistory& session = session_of(in);
    int const before = session.length();
    std::erase(in.history_place->document->nested, navigable->second.history);
    session.settle();
    if (session.length() != before)
        tell_host(in, HistoryChange::StepsDropped);
}

void commit_frame_place(Realm::Internals& in, dom::Element const& container, Realm::Internals& window, FrameArrival const& arrival)
{
    Realm::Internals::ChildNavigable& navigable = in.navigables[&container];
    window.frames_made = 0;
    window.scroll_owed = false;
    // (A frame about to be taken back to where it was has no place yet.)
    if (!navigable.history || (navigable.resume && !arrival.place)) {
        window.history_place.reset();
        return;
    }
    if (navigable.auxiliary)
        window.session = navigable.auxiliary->session;
    SessionHistory& session = navigable.auxiliary ? *navigable.auxiliary->session : session_of(in);
    if (arrival.place) {
        // Back at a place: the frames inside are taken up where they were.
        for (std::shared_ptr<NavigableHistory> const& kept : arrival.place->document->nested)
            kept->taken = false;
        window.history_place = arrival.place;
        window.scroll_owed = arrival.place->scroll.has_value() && !arrival.place->manual_scroll;
        js::Interpreter::RealmScope const inside(window.interpreter, window.realm_record);
        take_state(window, *arrival.place);
        return;
    }
    auto place = std::make_shared<HistoryPlace>();
    place->url = arrival.url;
    place->document = std::make_shared<HistoryDocument>();
    place->document->made = arrival.made;
    place->document->post = arrival.post;
    place->initial_blank = arrival.initial_blank;
    window.history_place = place;
    if (navigable.history->current && !arrival.replace) {
        session.add(*navigable.history, std::move(place));
        tell_host(in, HistoryChange::FramePushed);
        return;
    }
    // A frame's first place is reached with the document it is in.
    if (!navigable.history->current) {
        place->step = in.history_place ? in.history_place->step : session.step();
        navigable.history->places.push_back(place);
        navigable.history->current = std::move(place);
        return;
    }
    session.put(*navigable.history, std::move(place));
    tell_host(in, HistoryChange::FrameReplaced);
}

}
