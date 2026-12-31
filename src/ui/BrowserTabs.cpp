#include "ui/BrowserImpl.h"

namespace sashfold::ui {

bool Browser::Impl::worth_reopening(Tab const& tab)
{
    return std::any_of(tab.history.begin(), tab.history.end(), [](HistoryEntry const& entry) {
        return !is_about_blank(entry.url) && !is_about_newtab(entry.url);
    });
}

void Browser::Impl::remember_closed(std::size_t index)
{
    Tab& tab = tabs[index];
    // (A private tab that is closed is gone: nothing of it is kept.)
    if (!worth_reopening(tab) || is_private(tab.container))
        return;
    std::shared_ptr<KeptHistory> left;
    if (pages_in_engines) {
        tab.history = history_with_pages(tab); // the pages' bytes are the engine's
        if (tab.engine && tab.engine->threaded) {
            left = std::make_shared<KeptHistory>();
            std::lock_guard<std::mutex> const lock(tab.engine->mutex);
            tab.engine->leave_history = left;
        }
    } else if (HistoryEntry* const entry = tab.current()) {
        entry->scroll_y = tab.scroll_y;
    }
    closed_tabs.push_back(ClosedTab { std::move(tab.history), tab.index, tab.container, index,
        std::move(tab.favicon), std::move(tab.favicon_key), tab.pinned, std::move(left) });
    tab.history.clear();
    if (closed_tabs.size() > closed_tabs_kept)
        closed_tabs.erase(closed_tabs.begin());
}

void Browser::Impl::reopen_closed_tab()
{
    if (closed_tabs.empty())
        return;
    ClosedTab closed = std::move(closed_tabs.back());
    closed_tabs.pop_back();
    if (closed.history.empty())
        return;
    if (closed.left) {
        // With its pages, when its engine has ended and left them.
        std::lock_guard<std::mutex> const lock(closed.left->mutex);
        if (closed.left->ready && closed.left->history.size() == closed.history.size())
            closed.history = std::move(closed.left->history);
    }
    blur_address();
    Tab tab;
    tab.history = std::move(closed.history);
    tab.index = std::min(closed.index, tab.history.size() - 1);
    tab.container = std::move(closed.container);
    tab.favicon = std::move(closed.favicon);
    tab.favicon_key = std::move(closed.favicon_key);
    tab.scroll_y = tab.history[tab.index].scroll_y;
    // Pinned as it was, and so among the pinned tabs — or after them.
    tab.pinned = closed.pinned;
    closed.position = closed.pinned ? std::min(closed.position, pinned_count())
                                    : std::max(closed.position, pinned_count());
    std::size_t const at = insert_tab(closed.position, std::move(tab), true);
    show_kept(at);
}

void Browser::Impl::duplicate_tab(std::size_t index)
{
    if (index >= tabs.size())
        return;
    blur_address();
    Tab& from = tabs[index];
    Tab tab;
    tab.history = history_with_pages(from);
    tab.index = from.index;
    tab.container = from.container;
    tab.favicon = from.favicon; // the same picture, shared
    tab.favicon_key = from.favicon_key;
    tab.pinned = from.pinned; // a pinned tab's copy stands beside it, pinned
    tab.window = from.window;
    tab.opener_tab = tab_id(from);
    if (pages_in_engines) {
        // Where the page stands is what its engine's entry says.
        if (HistoryEntry const* const entry = tab.current())
            tab.scroll_y = entry->scroll_y;
    } else {
        if (HistoryEntry* const entry = tab.current())
            entry->scroll_y = from.scroll_y;
        tab.scroll_y = from.scroll_y;
    }
    std::size_t const at = insert_tab(index + 1, std::move(tab), true);
    show_kept(at);
}

std::size_t Browser::Impl::pinned_count() const
{
    std::size_t count = 0;
    while (count < tabs.size() && tabs[count].pinned)
        ++count;
    return count;
}

void Browser::Impl::move_tab(std::size_t from, std::size_t to)
{
    if (from >= tabs.size() || to >= tabs.size() || from == to)
        return;
    close_menus(); // a tab's menu names its tab by where it stood
    std::size_t const place_before = place_in_window(tabs[from]);
    auto const moved = [from, to](std::size_t index) {
        if (index == from)
            return to;
        if (from < to && index > from && index <= to)
            return index - 1;
        if (to < from && index >= to && index < from)
            return index + 1;
        return index;
    };
    if (from < to)
        std::rotate(tabs.begin() + static_cast<std::ptrdiff_t>(from), tabs.begin() + static_cast<std::ptrdiff_t>(from) + 1,
            tabs.begin() + static_cast<std::ptrdiff_t>(to) + 1);
    else
        std::rotate(tabs.begin() + static_cast<std::ptrdiff_t>(to), tabs.begin() + static_cast<std::ptrdiff_t>(from),
            tabs.begin() + static_cast<std::ptrdiff_t>(from) + 1);
    for (Pending& load : pending)
        load.tab = moved(load.tab);
    for (PendingWindow& window : pending_windows)
        window.opener = moved(window.opener);
    active = moved(active);
    opened_beside = 0;
    if (std::size_t const place = place_in_window(tabs[to]); place != place_before && !quiet_moves)
        tab_moves.push_back(TabMoved { tab_id(tabs[to]), tabs[to].window, tabs[to].window, place_before, place });
    refresh_hover();
    dirty.mark();
}

void Browser::Impl::set_pinned(std::size_t index, bool pinned)
{
    if (index >= tabs.size() || tabs[index].pinned == pinned)
        return;
    std::size_t const row = pinned_count();
    tabs[index].pinned = pinned;
    move_tab(index, pinned ? row : row - 1);
    close_menus();
    dirty.mark();
}

void Browser::Impl::show_kept(std::size_t index)
{
    Tab& tab = tabs[index];
    if (pages_in_engines) {
        // Its engine, made with the history the tab came with, shows it.
        ask(tab, [](Browser& shell) { shell.m_impl->show_kept(0); });
        sync_address();
        refresh_hover();
        dirty.mark();
        return;
    }
    HistoryEntry const* const entry = tab.current();
    if (entry && entry->unloaded) {
        ensure_loaded(index);
    } else {
        render(tab); // at the place its entry had scrolled to
        tab.status = "Done";
    }
    sync_address();
    refresh_hover();
    dirty.mark();
}

void Browser::Impl::request_close(std::size_t index)
{
    if (index < tabs.size() && !page_agrees_to_close(index, false))
        return;
    close_tab(index);
}

bool Browser::Impl::page_agrees_to_close(std::size_t index, bool with_window)
{
    Tab& tab = tabs[index];
    if (!pages_in_engines)
        return may_leave_page(tab, false);
    Engine* const engine = tab.engine.get();
    if (!engine || tab.close_agreed)
        return true;
    if (!engine->threaded)
        return may_leave_page(engine->page().tabs.front(), false);
    if (!tab.guards_leaving || std::exchange(tab.close_asked, true))
        return true;
    select_tab(index);
    ask(tab, [with_window](Browser& page) {
        bool const agreed = may_leave_page(page.m_impl->tabs.front(), false);
        page.m_impl->ask_shell([agreed, with_window](Impl& shell, std::size_t at) {
            shell.tabs[at].close_asked = false;
            shell.tabs[at].close_agreed = agreed && with_window;
            if (!agreed && with_window) {
                for (Tab& other : shell.tabs)
                    other.close_agreed = false; // the window stays, and so do they
            }
            if (agreed && with_window)
                shell.request_close_window();
            else if (agreed)
                shell.close_tab(at);
        });
    });
    return false;
}

void Browser::Impl::request_close_window()
{
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        if (!page_agrees_to_close(i, true)) {
            window_request = Browser::WindowRequest::None;
            return;
        }
    }
    window_request = Browser::WindowRequest::Close;
    dirty.mark();
}

std::uint64_t Browser::Impl::tab_after_closing(std::size_t index) const
{
    // A tab it opened; else one opened by its own opener, after it and then
    // before it; else the opener.
    Tab const& gone = tabs[index];
    auto const opened_by = [&](std::uint64_t id, bool before) -> std::uint64_t {
        for (std::size_t at = index + 1; at < tabs.size(); ++at) {
            if (tabs[at].returns_to_opener && tabs[at].opener_tab == id && tabs[at].window == gone.window)
                return tabs[at].id;
        }
        for (std::size_t at = index; before && at-- > 0;) {
            if (tabs[at].returns_to_opener && tabs[at].opener_tab == id && tabs[at].window == gone.window)
                return tabs[at].id;
        }
        return 0;
    };
    if (gone.id != 0) {
        if (std::uint64_t const child = opened_by(gone.id, false))
            return child;
    }
    if (!gone.returns_to_opener || gone.opener_tab == 0)
        return 0;
    if (std::uint64_t const beside = opened_by(gone.opener_tab, true))
        return beside;
    bool const there = std::any_of(tabs.begin(), tabs.end(), [&](Tab const& one) { return one.id == gone.opener_tab && one.window == gone.window; });
    return there ? gone.opener_tab : 0;
}

void Browser::Impl::close_tab(std::size_t index)
{
    if (panel && index == tabs.size() + 1) {
        close_panel();
        return;
    }
    if (dock && index == tabs.size() + 2) {
        close_dock();
        return;
    }
    if (index >= tabs.size())
        return;
    // Its opener sees it closed; the windows it opened see their opener gone.
    if (tabs[index].opener_link)
        bindings::opened_window_closed(*tabs[index].opener_link);
    for (std::shared_ptr<bindings::OpenerLink> const& link : tabs[index].opened_links)
        bindings::opener_window_closed(*link);
    close_menus();
    remember_closed(index);
    opened_beside = 0;
    // Its notices have no one left to tell: they are taken down.
    if (notifier) {
        for (auto it = shown_notices.begin(); it != shown_notices.end();) {
            if (tab_of_notice(it->second) == &tabs[index]) {
                notifier->close(it->first);
                it = shown_notices.erase(it);
            } else {
                ++it;
            }
        }
    }
    // Its security key requests end now, whenever its page's realm does.
    security_keys->cancel_owner(key_owner(tabs[index]));
    if (pages_in_engines) {
        if (tabs[index].page_fullscreen)
            window_request = Browser::WindowRequest::ExitFullscreen;
        retire(tabs[index]);
    } else if (tabs[index].realm) {
        script_started = std::chrono::steady_clock::now();
        tabs[index].realm->unload();
    }
    std::uint64_t const next = index == active ? tab_after_closing(index) : 0;
    tabs.erase(tabs.begin() + static_cast<std::ptrdiff_t>(index));
    for (Pending& load : pending) {
        if (load.tab > index)
            --load.tab;
    }
    pending.erase(std::remove_if(pending.begin(), pending.end(),
                      [&](Pending const& load) { return load.tab == index; }),
        pending.end());
    for (PendingWindow& window : pending_windows) {
        if (window.opener > index)
            --window.opener;
    }
    if (tabs.empty()) {
        add_blank_tab();
        focus_address(false);
    } else if (active > index) {
        --active; // the active tab shifted left
    } else if (active >= tabs.size()) {
        active = tabs.size() - 1; // closed the active, last tab
    }
    // Closing the active tab elsewhere activates its right-hand neighbor,
    // which now sits at the same index, unless it belongs with others.
    for (std::size_t at = 0; next != 0 && at < tabs.size(); ++at) {
        if (tabs[at].id == next && at != active) {
            select_tab(at);
            break;
        }
    }
    blur_address();
    sync_address();
    refresh_hover();
    dirty.mark();
    end_private_session_if_over();
}

void Browser::Impl::select_tab(std::size_t index)
{
    if (index >= tabs.size())
        return;
    if (index != active)
        leave_fullscreen(); // another tab comes forward with its chrome
    if (index != active)
        opened_beside = 0; // what another tab opens stands beside that tab
    // (The tab left was in front until now, however it came there.)
    if (tab_cycle.empty() && index != active && active < tabs.size())
        tabs[active].seen = ++seen_count;
    active = index;
    for (Tab& tab : tabs) {
        if (tab.window == tabs[index].window)
            tab.highlighted = false;
    }
    note_front();
    if (tab_cycle.empty())
        tabs[index].seen = ++seen_count;
    see_downloads_in_front();
    tell_shown();
    ensure_loaded(index); // a restored tab fetches its page now
    ensure_fresh(tabs[index]); // its scripts may have run while another tab showed
    blur_address();
    sync_address();
    if (find_open)
        update_matches(tabs[index]); // the query may have changed while another tab showed
    refresh_hover();
    dirty.mark();
}

void Browser::Impl::cycle_tabs_by_use(bool backwards)
{
    if (tab_cycle.empty()) {
        for (std::size_t i = 0; i < tabs.size(); ++i)
            tab_cycle.push_back(i);
        std::stable_sort(tab_cycle.begin(), tab_cycle.end(), [this](std::size_t a, std::size_t b) {
            if (a == active || b == active)
                return a == active && b != active;
            return tabs[a].seen > tabs[b].seen;
        });
        tab_cycle_at = 0;
    }
    std::size_t const count = tab_cycle.size();
    tab_cycle_at = (tab_cycle_at + (backwards ? count - 1 : 1)) % count;
    if (tab_cycle[tab_cycle_at] < tabs.size())
        select_tab(tab_cycle[tab_cycle_at]);
}

void Browser::Impl::end_tab_cycle()
{
    if (tab_cycle.empty())
        return;
    tab_cycle.clear();
    if (active < tabs.size())
        tabs[active].seen = ++seen_count;
}

bool Browser::Impl::bookmarks_bar_shown() const
{
    if (bookmarks.bar().children.empty())
        return false;
    switch (bookmarks.bar_mode()) {
    case BookmarksBarMode::Always: return true;
    case BookmarksBarMode::Never: return false;
    case BookmarksBarMode::NewTab: {
        Tab const* const tab = active_tab();
        return tab && tab->current() && is_about_newtab(tab->current()->url);
    }
    }
    return false;
}

}
