// A window that a page opened and the page that opened it, when the two pages
// are in two processes, and message ports between two: what goes from one to the
// other goes through here (bindings/Away.h). The browser's window knows which
// page each side shows and which process each port is in, so a page's word for
// neither is taken; what one page may not do to another is stopped here.

#include "ui/BrowserImpl.h"

namespace sashfold::ui {

// --- The page's side -----------------------------------------------------------------------------

void Browser::Impl::link_up(std::shared_ptr<bindings::OpenerLink> const& link, bool opened)
{
    if (!link || !engine_self || !engine_self->away)
        return;
    bindings::OpenerLinkName const name = bindings::opener_link_name(*link);
    bindings::opener_link_says(*link, opened, [this, name, here = std::weak_ptr<bool>(here_still)](bindings::WindowDeed deed) {
        if (!here.expired())
            ask_shell(asks::DoToWindow { name.engine, name.number, std::move(deed) });
    });
}

std::pair<std::shared_ptr<bindings::OpenerLink>, bool> Browser::Impl::link_called(bindings::OpenerLinkName name) const
{
    if (tabs.empty())
        return {};
    Tab const& tab = tabs.front();
    if (tab.opener_link && bindings::opener_link_name(*tab.opener_link) == name)
        return { tab.opener_link, true };
    for (std::shared_ptr<bindings::OpenerLink> const& link : tab.opened_links) {
        if (link && bindings::opener_link_name(*link) == name)
            return { link, false };
    }
    return {};
}

void Browser::Impl::done_to_window(news::DoneToWindow told)
{
    auto const [link, opened] = link_called({ told.engine, told.number });
    if (link && told.is.to_opened == opened)
        bindings::opener_link_takes(link, std::move(told.is));
}

void Browser::Impl::link_is(news::LinkIs const& told)
{
    auto const [link, opened] = link_called({ told.engine, told.number });
    if (!link)
        return;
    bindings::opener_link_cut(*link, told.severed, told.disowned);
    bindings::opener_link_side_is(*link, !opened, told.away);
}

// --- The window's side ---------------------------------------------------------------------------

Browser::Impl::Tab* Browser::Impl::tab_at(bindings::OpenerLinkName name, bool opened)
{
    auto const is = [name](std::shared_ptr<bindings::OpenerLink> const& link) { return link && bindings::opener_link_name(*link) == name; };
    for (Tab& tab : tabs) {
        if (opened ? is(tab.opener_link) : std::any_of(tab.opened_links.begin(), tab.opened_links.end(), is))
            return &tab;
    }
    return nullptr;
}

void Browser::Impl::see_to_links()
{
    if (engine_self || links_between.empty())
        return;
    for (auto& [name, link] : links_between) {
        Tab* const at[2] = { tab_at(name, false), tab_at(name, true) };
        std::shared_ptr<Engine> const in[2] = { at[0] ? at[0]->engine : nullptr, at[1] ? at[1]->engine : nullptr };
        for (int side = 0; side < 2; ++side) {
            std::shared_ptr<Engine> const& its = in[side];
            std::shared_ptr<Engine> const& other = in[1 - side];
            if (!its || !its->line || its->kind != PageKind::Web)
                continue;
            // (One that shows a page of the browser's own, or none, is away.)
            bool const away = !other || !other->line || other->process.lock() != its->process.lock();
            LinkBetween::Told const now { its->number, away, link.severed, link.disowned };
            if (std::exchange(link.told[side], now) != now)
                tell_page(*at[side], news::LinkIs { name.engine, name.number, away, link.severed, link.disowned });
        }
    }
}

void Browser::Impl::pass_to_window(bindings::OpenerLinkName name, LinkBetween& link, int side)
{
    Tab* const tab = tab_at(name, side == 1);
    if (!tab || !tab->engine || !tab->engine->line || link.there[side] != tab->engine->number)
        return; // (held until its document has come)
    std::deque<LinkBetween::Held> const held = std::exchange(link.held[side], {});
    link.held_bytes[side] = 0;
    for (auto const& [deed, from] : held) {
        // A message for a certain origin is not shown to a page of another.
        if (deed.required && tab->engine->site && !tab->engine->site->may_be_from(*deed.required))
            continue;
        if (!move_ports(deed.ports, from.lock(), tab->engine->process.lock()))
            continue;
        tell_page(*tab, news::DoneToWindow { name.engine, name.number, deed });
    }
}

void Browser::Impl::hear_window_deed(std::size_t at, std::shared_ptr<Engine> const& engine, asks::DoToWindow& asked)
{
    if (at >= tabs.size() || !engine || !engine->line || tabs[at].engine != engine)
        return;
    bindings::OpenerLinkName const name { asked.engine, asked.number };
    auto const found = links_between.find(name);
    if (found == links_between.end())
        return; // (its window has closed since)
    LinkBetween& link = found->second;
    Tab* const opener = tab_at(name, false);
    Tab* const opened = tab_at(name, true);
    bindings::WindowDeed& deed = asked.is;
    using What = bindings::WindowDeed::What;
    bool const of_itself = deed.what == What::There || deed.what == What::Severed || deed.what == What::Disowned;
    int const side = &tabs[at] == opened ? 1 : 0;
    if ((side == 0 && &tabs[at] != opener) || deed.to_opened != (of_itself ? side == 1 : side == 0)) {
        std::cerr << "a page's process spoke for a window that is not its own\n";
        return;
    }
    // (A frame's script may be the one that does it.)
    if (!deed.origin.empty() && engine->site && !engine->site->may_be_from(deed.origin)) {
        std::cerr << "a page of " << engine->site->is() << " was refused to speak as " << deed.origin << "\n";
        return;
    }
    if (of_itself) {
        if (deed.what == What::There) {
            link.there[side] = engine->number;
            if (side == 0) {
                link.opener_origin = std::move(deed.origin);
                link.opener_policy = deed.policy;
            }
            pass_to_window(name, link, side);
        } else if (deed.what == What::Severed) {
            link.severed = true;
            link.held[0].clear();
            link.held[1].clear();
        } else {
            link.disowned = true;
        }
        see_to_links();
        return;
    }
    Tab* const other = side == 0 ? opened : opener;
    if (link.severed || !other)
        return;
    // (One of the browser's own pages is no page's to send away or to close.)
    bool const own = other->engine && other->engine->kind == PageKind::Own;
    std::size_t const there = index_of(*other);
    switch (deed.what) {
    case What::Message: {
        // (To one whose page has not come yet: as many as fit in there.)
        int const to = 1 - side;
        std::size_t const size = deed.message.size() + deed.origin.size() + 256;
        if (size > most_held_for_window - std::min(link.held_bytes[to], most_held_for_window)) {
            std::cerr << "a message to a window that shows no page yet was dropped\n";
            return;
        }
        link.held_bytes[to] += size;
        link.held[to].push_back({ std::move(deed), engine->process });
        pass_to_window(name, link, to);
        return;
    }
    case What::Navigate: {
        std::optional<net::Url> const url = net::parse_url(deed.address);
        if (own || !url || url->scheme == "javascript" || !may_name(*engine, *url))
            return;
        SentBy by { deed.origin == "null" ? std::string() : deed.origin + "/", deed.origin == "null", std::string() };
        if (std::optional<net::Url> const from = net::parse_url(deed.referrer); from && (!engine->site || engine->site->may_be_from(from->serialize_origin())))
            by.referrer = deed.referrer;
        queue(there, *url, Mode::Push, false, std::nullopt, false, std::move(by));
        return;
    }
    case What::Close:
        if (side == 0 && !own) // (a script closes the window it opened)
            close_tab(there);
        return;
    case What::Focus: select_tab(there); return;
    case What::There:
    case What::Severed:
    case What::Disowned: return;
    }
}

bindings::OpenerLinkState Browser::Impl::link_state(bindings::OpenerLink const& is) const
{
    bindings::OpenerLinkState state;
    state.name = bindings::opener_link_name(is);
    if (auto const found = links_between.find(state.name); found != links_between.end()) {
        state.opener_origin = found->second.opener_origin;
        state.opener_policy = found->second.opener_policy;
        state.severed = found->second.severed;
        state.disowned = found->second.disowned;
    }
    bindings::opener_link_gone(is, state.closed, state.opener_gone);
    return state;
}

}
