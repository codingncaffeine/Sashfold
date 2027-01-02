#include "ext/Bus.h"

#include "core/Timeline.h"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace sashfold::ext {

namespace {

constexpr std::string_view no_receiver = "Could not establish connection. Receiving end does not exist.";
constexpr std::string_view port_closed
    = "A listener indicated an asynchronous response by returning true, but the message channel closed before a response was received";

void call_all(std::vector<std::function<void()>> const& wakes)
{
    for (std::function<void()> const& wake : wakes) {
        if (wake)
            wake();
    }
}

}

std::string json_quoted(std::string_view text)
{
    std::string out = "\"";
    for (unsigned char const c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20) {
                char buffer[8];
                std::snprintf(buffer, sizeof buffer, "\\u%04x", c);
                out += buffer;
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    out.push_back('"');
    return out;
}

std::string timeline_name(Context const& context)
{
    char const* const kind = context.kind == ContextKind::Background ? "background"
        : context.kind == ContextKind::Page                          ? (context.offscreen ? "offscreen" : "page")
        : context.user_script                                        ? "user-script"
                                                                     : "content";
    std::string out = "#" + std::to_string(context.id) + " " + context.extension.substr(0, 12) + " " + kind;
    if (context.tab != 0)
        out += " tab " + std::to_string(context.tab) + " frame " + std::to_string(context.frame);
    if (!context.document.empty())
        out += " doc " + context.document.substr(0, 8);
    return out;
}

std::uint64_t Bus::join(Context context, std::function<void()> wake)
{
    std::lock_guard lock(m_mutex);
    auto const expected = context.kind == ContextKind::Background ? coming(context.extension) : m_members.end();
    context.id = expected != m_members.end() ? expected->first : m_next++;
    context.joined = std::chrono::steady_clock::now();
    std::uint64_t const id = context.id;
    if (timeline_on())
        timeline(timeline_name(context), "joins at " + timeline_text(context.url, 200));
    std::deque<Member::Left> inbox;
    if (context.kind == ContextKind::Background) {
        if (auto const greeting = m_greetings.find(context.extension); greeting != m_greetings.end()) {
            for (std::string& event : greeting->second)
                inbox.push_back({ ++m_event, std::move(event), context.joined });
            m_greetings.erase(greeting);
        }
        if (expected != m_members.end()) {
            for (Member::Left& left : expected->second.inbox)
                inbox.push_back({ ++m_event, std::move(left.event), left.at });
        }
    }
    m_members[id] = Member { std::move(context), std::move(wake), std::move(inbox) };
    return id;
}

std::map<std::uint64_t, Bus::Member>::iterator Bus::coming(std::string_view extension)
{
    return std::find_if(m_members.begin(), m_members.end(), [&](auto const& one) { return one.second.coming && one.second.context.extension == extension; });
}

void Bus::expect(std::string_view extension, std::string url)
{
    std::lock_guard lock(m_mutex);
    if (coming(extension) != m_members.end())
        return;
    Member member;
    member.context.id = m_next++;
    member.context.extension = extension;
    member.context.kind = ContextKind::Background;
    member.context.url = std::move(url);
    member.context.joined = std::chrono::steady_clock::now();
    member.coming = true;
    m_members[member.context.id] = std::move(member);
}

void Bus::expect_no_more(std::string_view extension)
{
    std::uint64_t id = 0;
    {
        std::lock_guard lock(m_mutex);
        if (auto const found = coming(extension); found != m_members.end())
            id = found->first;
    }
    if (id != 0)
        leave(id);
}

void Bus::put_in(Member& member, std::string event)
{
    member.inbox.push_back({ ++m_event, std::move(event), std::chrono::steady_clock::now() });
}

std::string Bus::take_out(Member& member)
{
    Member::Left first = std::move(member.inbox.front());
    member.inbox.pop_front();
    if (timeline_on()) {
        auto const waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - first.at).count();
        timeline(timeline_name(member.context), "hears " + timeline_text(first.event) + " after " + std::to_string(waited) + " ms");
    }
    return std::move(first.event);
}

void Bus::leave_event(std::uint64_t to, std::string event, std::vector<std::function<void()>>& wakes)
{
    auto const member = m_members.find(to);
    if (member == m_members.end()) {
        if (timeline_on())
            timeline("#" + std::to_string(to), "is gone and never hears " + timeline_text(event));
        return;
    }
    put_in(member->second, std::move(event));
    wakes.push_back(member->second.wake);
}

void Bus::finish_request(std::uint64_t request, Request& state, bool closed, std::vector<std::function<void()>>& wakes)
{
    if (!state.asked.empty() || !state.later.empty())
        return;
    std::string event = "{\"type\":\"reply\",\"id\":" + std::to_string(request);
    if (closed)
        event += ",\"error\":" + json_quoted(port_closed);
    else if (!state.heard)
        event += ",\"error\":" + json_quoted(no_receiver);
    else
        event += ",\"unanswered\":true";
    event += "}";
    leave_event(state.from, std::move(event), wakes);
    m_requests.erase(request);
}

void Bus::drop_from_port(std::uint64_t port, std::uint64_t who, std::vector<std::function<void()>>& wakes)
{
    auto const found = m_ports.find(port);
    if (found == m_ports.end())
        return;
    Port& state = found->second;
    std::string const gone = "{\"type\":\"port.disconnect\",\"port\":" + std::to_string(port) + "}";
    if (who == state.opener) {
        for (std::uint64_t const other : state.asked)
            leave_event(other, gone, wakes);
        for (std::uint64_t const other : state.taken)
            leave_event(other, gone, wakes);
        m_ports.erase(found);
        return;
    }
    bool const had_taken = state.taken.erase(who) > 0;
    state.asked.erase(who);
    if (state.asked.empty() && state.taken.empty()) {
        // The last of the other end: the opener's port closes — as an error
        // when no one ever took it.
        std::string event = "{\"type\":\"port.disconnect\",\"port\":" + std::to_string(port);
        if (!had_taken)
            event += ",\"error\":" + json_quoted(no_receiver);
        event += "}";
        leave_event(state.opener, std::move(event), wakes);
        m_ports.erase(found);
    }
}

void Bus::leave(std::uint64_t id)
{
    std::vector<std::function<void()>> wakes;
    {
        std::lock_guard lock(m_mutex);
        auto const leaving = m_members.find(id);
        if (leaving == m_members.end())
            return;
        if (timeline_on()) {
            std::string const name = timeline_name(leaving->second.context);
            for (Member::Left const& left : leaving->second.inbox)
                timeline(name, "never heard " + timeline_text(left.event));
            timeline(name, "leaves");
        }
        m_members.erase(leaving);
        std::vector<std::uint64_t> requests;
        for (auto const& [number, state] : m_requests)
            requests.push_back(number);
        for (std::uint64_t const number : requests) {
            Request& state = m_requests[number];
            if (state.from == id) {
                m_requests.erase(number);
                continue;
            }
            bool const promised = state.later.erase(id) > 0;
            bool const asked = state.asked.erase(id) > 0;
            if (promised || asked)
                finish_request(number, state, promised, wakes);
        }
        std::vector<std::uint64_t> ports;
        for (auto const& [number, state] : m_ports) {
            if (state.opener == id || state.asked.contains(id) || state.taken.contains(id))
                ports.push_back(number);
        }
        for (std::uint64_t const number : ports)
            drop_from_port(number, id, wakes);
    }
    call_all(wakes);
}

std::vector<std::string> Bus::take(std::uint64_t id)
{
    std::lock_guard lock(m_mutex);
    auto const member = m_members.find(id);
    if (member == m_members.end())
        return {};
    std::vector<std::string> events;
    while (!member->second.inbox.empty())
        events.push_back(take_out(member->second));
    return events;
}

std::uint64_t Bus::last_event() const
{
    std::lock_guard lock(m_mutex);
    return m_event;
}

std::optional<std::pair<std::uint64_t, std::string>> Bus::take_first(std::vector<std::uint64_t> const& ids, std::uint64_t last)
{
    std::lock_guard lock(m_mutex);
    auto first = m_members.end();
    for (std::uint64_t const id : ids) {
        auto const member = m_members.find(id);
        if (member == m_members.end() || member->second.inbox.empty() || member->second.inbox.front().number > last)
            continue;
        if (first == m_members.end() || member->second.inbox.front().number < first->second.inbox.front().number)
            first = member;
    }
    if (first == m_members.end())
        return std::nullopt;
    return std::pair<std::uint64_t, std::string> { first->first, take_out(first->second) };
}

bool Bus::waiting() const
{
    std::lock_guard lock(m_mutex);
    for (auto const& [id, member] : m_members) {
        if (!member.inbox.empty())
            return true;
    }
    return false;
}

bool Bus::waiting(std::uint64_t id) const
{
    std::lock_guard lock(m_mutex);
    auto const member = m_members.find(id);
    return member != m_members.end() && !member->second.inbox.empty();
}

bool Bus::empty() const
{
    std::lock_guard lock(m_mutex);
    return m_members.empty();
}

void Bus::greet(std::string_view extension, std::string event)
{
    std::lock_guard lock(m_mutex);
    if (timeline_on())
        timeline(std::string(extension.substr(0, 12)), "kept for its background's next start: " + timeline_text(event));
    m_greetings[std::string(extension)].push_back(std::move(event));
}

std::optional<Context> Bus::context(std::uint64_t id) const
{
    std::lock_guard lock(m_mutex);
    auto const member = m_members.find(id);
    return member != m_members.end() ? std::optional<Context>(member->second.context) : std::nullopt;
}

void Bus::name_document(std::uint64_t id, std::string document, std::string origin)
{
    std::lock_guard lock(m_mutex);
    if (auto const member = m_members.find(id); member != m_members.end()) {
        member->second.context.document = std::move(document);
        member->second.context.origin = std::move(origin);
    }
}

std::vector<Context> Bus::contexts(std::string_view extension) const
{
    std::lock_guard lock(m_mutex);
    std::vector<Context> out;
    for (auto const& [id, member] : m_members) {
        if (member.context.extension == extension)
            out.push_back(member.context);
    }
    return out;
}

void Bus::moved(std::uint64_t id, std::string url)
{
    std::lock_guard lock(m_mutex);
    auto const member = m_members.find(id);
    if (member != m_members.end())
        member->second.context.url = std::move(url);
}

std::uint64_t Bus::new_id()
{
    std::lock_guard lock(m_mutex);
    return m_next++;
}

void Bus::post(std::uint64_t to, std::string event)
{
    std::vector<std::function<void()>> wakes;
    {
        std::lock_guard lock(m_mutex);
        leave_event(to, std::move(event), wakes);
    }
    call_all(wakes);
}

void Bus::post_all(std::string_view extension, std::string const& event, std::function<bool(Context const&)> const& wanted)
{
    std::vector<std::function<void()>> wakes;
    {
        std::lock_guard lock(m_mutex);
        for (auto& [id, member] : m_members) {
            if (member.context.extension != extension || (wanted && !wanted(member.context)))
                continue;
            put_in(member, event);
            wakes.push_back(member.wake);
        }
    }
    call_all(wakes);
}

namespace {

// The text a member of an object written without spaces has, changed; false
// where there is no such member. (A quote within a text is escaped, so that
// `,"name":"` stands nowhere but before a member's text.)
bool replace_text_member(std::string& object, std::string_view name, std::string_view text)
{
    std::string const opening = ",\"" + std::string(name) + "\":\"";
    std::size_t const at = object.find(opening);
    if (at == std::string::npos)
        return false;
    std::size_t const begin = at + opening.size() - 1;
    std::size_t end = begin + 1;
    while (end < object.size() && object[end] != '"')
        end += object[end] == '\\' ? 2 : 1;
    if (end >= object.size())
        return false;
    object.replace(begin, end + 1 - begin, json_quoted(text));
    return true;
}

}

void Bus::tab_is(std::uint64_t tab, std::string for_chrome, std::string for_firefox)
{
    std::lock_guard lock(m_mutex);
    if (for_chrome.empty() && for_firefox.empty()) {
        m_tabs.erase(tab);
        m_shown.erase(tab);
    } else {
        m_tabs[tab] = { std::move(for_chrome), std::move(for_firefox) };
    }
}

void Bus::tab_shows(std::uint64_t tab, std::string address, std::string title, bool loading)
{
    std::lock_guard lock(m_mutex);
    m_shown[tab] = { std::move(address), std::move(title), loading };
}

std::string Bus::tab_told(std::uint64_t tab, bool chrome) const
{
    std::lock_guard lock(m_mutex);
    auto const found = m_tabs.find(tab);
    if (found == m_tabs.end())
        return {};
    std::string told = chrome ? found->second.first : found->second.second;
    auto const shown = m_shown.find(tab);
    if (shown == m_shown.end() || !replace_text_member(told, "url", shown->second.address))
        return told;
    replace_text_member(told, "title", shown->second.title.empty() ? shown->second.address : shown->second.title);
    replace_text_member(told, "status", shown->second.loading ? "loading" : "complete");
    return told;
}

std::uint64_t Bus::send_message(std::uint64_t from, std::vector<std::uint64_t> const& to, std::string_view message_json,
    std::string_view sender_json, bool external)
{
    std::vector<std::function<void()>> wakes;
    std::uint64_t request = 0;
    {
        std::lock_guard lock(m_mutex);
        Request state;
        state.from = from;
        for (std::uint64_t const target : to) {
            if (target != from && m_members.contains(target))
                state.asked.insert(target);
        }
        if (state.asked.empty())
            return 0;
        request = m_next++;
        std::string const event = "{\"type\":\"message\",\"request\":" + std::to_string(request) + ",\"message\":"
            + std::string(message_json.empty() ? std::string_view("null") : message_json) + ",\"sender\":"
            + std::string(sender_json.empty() ? std::string_view("{}") : sender_json) + (external ? ",\"external\":true}" : "}");
        for (std::uint64_t const target : state.asked)
            leave_event(target, event, wakes);
        m_requests[request] = std::move(state);
    }
    call_all(wakes);
    return request;
}

void Bus::respond(std::uint64_t request, std::uint64_t from, std::string_view result_json, std::optional<std::string> const& error)
{
    std::vector<std::function<void()>> wakes;
    {
        std::lock_guard lock(m_mutex);
        auto const found = m_requests.find(request);
        if (found == m_requests.end() || (!found->second.asked.contains(from) && !found->second.later.contains(from)))
            return;
        std::string event = "{\"type\":\"reply\",\"id\":" + std::to_string(request);
        if (error)
            event += ",\"error\":" + json_quoted(*error);
        else if (!result_json.empty())
            event += ",\"result\":" + std::string(result_json);
        event += "}";
        leave_event(found->second.from, std::move(event), wakes);
        m_requests.erase(found);
    }
    call_all(wakes);
}

void Bus::decline(std::uint64_t request, std::uint64_t from, Declined how)
{
    std::vector<std::function<void()>> wakes;
    {
        std::lock_guard lock(m_mutex);
        auto const found = m_requests.find(request);
        if (found == m_requests.end())
            return;
        Request& state = found->second;
        if (state.asked.erase(from) == 0)
            return;
        if (how != Declined::NoListener)
            state.heard = true;
        if (how == Declined::Later)
            state.later.insert(from);
        finish_request(request, state, false, wakes);
    }
    call_all(wakes);
}

std::uint64_t Bus::open_port(std::uint64_t from, std::vector<std::uint64_t> const& to, std::string_view name_json,
    std::string_view sender_json, bool external)
{
    std::vector<std::function<void()>> wakes;
    std::uint64_t port = 0;
    {
        std::lock_guard lock(m_mutex);
        Port state;
        state.opener = from;
        for (std::uint64_t const target : to) {
            if (target != from && m_members.contains(target))
                state.asked.insert(target);
        }
        if (state.asked.empty())
            return 0;
        port = m_next++;
        std::string const event = "{\"type\":\"connect\",\"port\":" + std::to_string(port) + ",\"name\":"
            + std::string(name_json.empty() ? std::string_view("\"\"") : name_json) + ",\"sender\":"
            + std::string(sender_json.empty() ? std::string_view("{}") : sender_json) + (external ? ",\"external\":true}" : "}");
        for (std::uint64_t const target : state.asked)
            leave_event(target, event, wakes);
        m_ports[port] = std::move(state);
    }
    call_all(wakes);
    return port;
}

void Bus::accept_port(std::uint64_t port, std::uint64_t from)
{
    std::lock_guard lock(m_mutex);
    auto const found = m_ports.find(port);
    if (found != m_ports.end() && found->second.asked.erase(from) > 0)
        found->second.taken.insert(from);
}

void Bus::decline_port(std::uint64_t port, std::uint64_t from)
{
    std::vector<std::function<void()>> wakes;
    {
        std::lock_guard lock(m_mutex);
        auto const found = m_ports.find(port);
        if (found != m_ports.end() && found->second.asked.contains(from))
            drop_from_port(port, from, wakes);
    }
    call_all(wakes);
}

void Bus::port_post(std::uint64_t port, std::uint64_t from, std::string_view message_json)
{
    std::vector<std::function<void()>> wakes;
    {
        std::lock_guard lock(m_mutex);
        auto const found = m_ports.find(port);
        if (found == m_ports.end())
            return;
        Port const& state = found->second;
        std::string const event = "{\"type\":\"port.message\",\"port\":" + std::to_string(port) + ",\"message\":"
            + std::string(message_json.empty() ? std::string_view("null") : message_json) + "}";
        if (from == state.opener) {
            // To everyone at the other end, those who have not said yet
            // whether they take it included: what the opener posts at once
            // is there when a listener takes the port.
            for (std::uint64_t const other : state.asked)
                leave_event(other, event, wakes);
            for (std::uint64_t const other : state.taken)
                leave_event(other, event, wakes);
        } else if (state.taken.contains(from)) {
            leave_event(state.opener, event, wakes);
        }
    }
    call_all(wakes);
}

void Bus::port_disconnect(std::uint64_t port, std::uint64_t from)
{
    std::vector<std::function<void()>> wakes;
    {
        std::lock_guard lock(m_mutex);
        auto const found = m_ports.find(port);
        if (found == m_ports.end())
            return;
        Port& state = found->second;
        if (from == state.opener) {
            drop_from_port(port, from, wakes);
        } else if (state.taken.contains(from)) {
            // Any one of the other end that hangs up closes the port,
            // whoever else has taken it; only the opener is told (Chrome).
            leave_event(state.opener, "{\"type\":\"port.disconnect\",\"port\":" + std::to_string(port) + "}", wakes);
            m_ports.erase(found);
        }
    }
    call_all(wakes);
}

}
