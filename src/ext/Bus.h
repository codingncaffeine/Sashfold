#pragma once

// How the parts of an extension reach each other. An extension runs in
// several places at once — its background, its pages in tabs, its scripts
// in the pages of the web — each on a thread of its own. Each joins the bus
// as a context and is handed events: JSON texts left in its inbox, which it
// takes and acts on in its own turn, on its own thread. Nothing here calls
// into a script; the bus only carries.
//
// It carries messages and their answers (runtime.sendMessage), ports
// (runtime.connect), and whatever else the host has to say to a context —
// the answer to a call that could not be answered at once, a change to the
// extension's storage, an event of the API. A message, a port's name and
// what a sender says of itself are JSON the scripts' side made and reads;
// the bus passes them on without looking inside.
//
// An event is one of:
//   {"type":"reply","id":N,"result":…}            the answer to a call or a message (no result: undefined)
//   {"type":"reply","id":N,"error":"…"}
//   {"type":"message","request":N,"message":…,"sender":{…}}
//   {"type":"connect","port":N,"name":"…","sender":{…}}
//   {"type":"port.message","port":N,"message":…}
//   {"type":"port.disconnect","port":N[,"error":"…"]}
//   {"type":"event","name":"tabs.onUpdated","args":[…]}
//
// Every member may be called from any thread.

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ext {

enum class ContextKind : std::uint8_t {
    Background,
    Page, // one of the extension's own pages, in a tab or a popup
    Content, // its script in a page of the web
};

struct Context {
    std::uint64_t id = 0; // given by join
    std::string extension;
    ContextKind kind = ContextKind::Page;
    std::uint64_t tab = 0; // the tab it is in; 0 for none
    std::uint64_t frame = 0; // 0: the tab's top document
    std::string url;
    std::string origin; // its document's, where that is not its address's
    std::string document; // its document's name to extensions; empty for a worker
    bool private_tab = false;
    bool user_script = false; // a world user scripts run in, not the extension's own scripts
    bool offscreen = false; // a document made through the offscreen API
    std::chrono::steady_clock::time_point joined {}; // when; given by join
};

// How a listener answered a message it was handed.
enum class Declined : std::uint8_t {
    NoListener, // nothing was listening there
    NoAnswer, // listeners ran, and none answers
    Later, // one said it will answer
};

class Bus {
public:
    // Joins, and is told (`wake`, from any thread) whenever an event is
    // left for it. The identity it is known by from then on.
    std::uint64_t join(Context context, std::function<void()> wake);
    // Leaves: its ports close, and what waited on its answer goes on
    // without it.
    void leave(std::uint64_t id);
    // The events left for it since it last took them, in order.
    std::vector<std::string> take(std::uint64_t id);
    // Of the events left for any of these, the one that was left first, and
    // whose it is: a tab's documents hear things in the order they were
    // said. Only of those numbered up to `last` (last_event()): what comes
    // of handing one over is for the next round.
    std::optional<std::pair<std::uint64_t, std::string>> take_first(std::vector<std::uint64_t> const& ids, std::uint64_t last);
    std::uint64_t last_event() const;
    // Whether any context has events it has not taken; whether this one has.
    bool waiting() const;
    bool waiting(std::uint64_t id) const;
    // Whether no context has joined at all.
    bool empty() const;
    // An event for the extension's background, whenever it next starts: it
    // is the first thing left for the background that joins.
    void greet(std::string_view extension, std::string event);
    // The extension's background is on its way: from now on it is there for
    // whoever speaks to it, and what it is sent waits until it joins. (A page
    // the browser opens as it starts is often there first.)
    void expect(std::string_view extension, std::string url);
    // It is not coming after all: who waits on it is told that no one is there.
    void expect_no_more(std::string_view extension);

    std::optional<Context> context(std::uint64_t id) const;
    std::vector<Context> contexts(std::string_view extension) const;
    // Changes what is known of a context that stays: its page went elsewhere.
    void moved(std::uint64_t id, std::string url);
    // The document of one that joined before its document was there: a
    // page of an extension's in a frame.
    void name_document(std::uint64_t id, std::string document, std::string origin);

    // --- The tabs a sender is in ---------------------------------------------------
    // What the shell says of a tab, as the API describes one, for Chrome's
    // extensions and for Firefox's; both empty when the tab is gone.
    void tab_is(std::uint64_t tab, std::string for_chrome, std::string for_firefox);
    // What the tab's own page says of itself before it sends word: newer
    // than what the shell last heard, which has its turn after the page's
    // first scripts have run.
    void tab_shows(std::uint64_t tab, std::string address, std::string title, bool loading);
    std::string tab_told(std::uint64_t tab, bool chrome) const;

    // A number no call, message or port has had.
    std::uint64_t new_id();
    void post(std::uint64_t to, std::string event);
    // The same event to every context of the extension that `wanted` takes.
    void post_all(std::string_view extension, std::string const& event, std::function<bool(Context const&)> const& wanted = nullptr);

    // --- Messages ----------------------------------------------------------------
    // Hands the message to each of `to`. The request's number, by which the
    // sender is later sent one "reply"; 0 when there is no one to hand it to.
    std::uint64_t send_message(std::uint64_t from, std::vector<std::uint64_t> const& to, std::string_view message_json,
        std::string_view sender_json, bool external = false);
    // A receiver's answer: the first one is the sender's reply. Or, with
    // `error`, that it failed, and how.
    void respond(std::uint64_t request, std::uint64_t from, std::string_view result_json, std::optional<std::string> const& error = std::nullopt);
    // A receiver that does not answer now. Once none is left that may, the
    // sender is told: no answer ("unanswered"), or that no one was listening.
    void decline(std::uint64_t request, std::uint64_t from, Declined how);

    // --- Ports -------------------------------------------------------------------
    // Opens a port from `from` to each of `to`, who hear "connect". Its
    // number; 0 when there is no one to connect to.
    std::uint64_t open_port(std::uint64_t from, std::vector<std::uint64_t> const& to, std::string_view name_json,
        std::string_view sender_json, bool external = false);
    // A receiver takes the port (it has a listener for it), or does not.
    void accept_port(std::uint64_t port, std::uint64_t from);
    void decline_port(std::uint64_t port, std::uint64_t from);
    // A message through the port, to its other end.
    void port_post(std::uint64_t port, std::uint64_t from, std::string_view message_json);
    void port_disconnect(std::uint64_t port, std::uint64_t from);

private:
    struct Member {
        Context context;
        std::function<void()> wake;
        struct Left {
            std::uint64_t number = 0; // which grows from each event to the next
            std::string event;
            std::chrono::steady_clock::time_point at {};
        };
        std::deque<Left> inbox;
        bool coming = false; // a background that has not joined yet
    };
    struct Request {
        std::uint64_t from = 0;
        std::set<std::uint64_t> asked; // have not said anything yet
        std::set<std::uint64_t> later; // said they will answer
        bool heard = false; // some listener ran
    };
    struct Port {
        std::uint64_t opener = 0;
        std::set<std::uint64_t> asked; // have not taken it or turned it down yet
        std::set<std::uint64_t> taken;
    };

    // (All with the lock held; the wakes to call are gathered and called
    // once it is let go.)
    void put_in(Member& member, std::string event);
    std::map<std::uint64_t, Member>::iterator coming(std::string_view extension);
    std::string take_out(Member& member); // the first of its inbox
    void leave_event(std::uint64_t to, std::string event, std::vector<std::function<void()>>& wakes);
    void finish_request(std::uint64_t request, Request& state, bool closed, std::vector<std::function<void()>>& wakes);
    void drop_from_port(std::uint64_t port, std::uint64_t who, std::vector<std::function<void()>>& wakes);

    mutable std::mutex m_mutex;
    std::map<std::uint64_t, Member> m_members;
    std::map<std::uint64_t, Request> m_requests;
    std::map<std::uint64_t, Port> m_ports;
    std::map<std::string, std::vector<std::string>, std::less<>> m_greetings;
    std::map<std::uint64_t, std::pair<std::string, std::string>> m_tabs;
    struct Shown {
        std::string address;
        std::string title;
        bool loading = false;
    };
    std::map<std::uint64_t, Shown> m_shown;
    std::uint64_t m_next = 1;
    std::uint64_t m_event = 0; // the last one left for anybody
};

// The part of an extension a line of the timeline is about (core/Timeline.h).
std::string timeline_name(Context const& context);

// A text as a JSON string, for the events and answers put together by hand.
std::string json_quoted(std::string_view text);

}
