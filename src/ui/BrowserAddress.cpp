#include "ui/BrowserImpl.h"

namespace sashfold::ui {

void Browser::Impl::ensure_loaded(std::size_t index)
{
    if (index >= tabs.size())
        return;
    HistoryEntry const* const entry = tabs[index].current();
    if (entry && entry->unloaded)
        queue(index, entry->url, Mode::Replace);
}

std::string Browser::Impl::display_url(HistoryEntry const& entry) const
{
    if (is_about_blank(entry.url) || is_about_newtab(entry.url))
        return {};
    if (entry.internal && !entry.error.empty())
        return entry.url.serialize();
    return entry.final_url.serialize();
}

std::string Browser::Impl::tab_title(Tab const& tab) const
{
    HistoryEntry const* const entry = tab.current();
    if (!entry)
        return "New Tab";
    if (!entry->title.empty())
        return entry->title;
    std::string const url = display_url(*entry);
    return url.empty() ? "New Tab" : url;
}

void Browser::Impl::sync_address()
{
    if (address_focus)
        return;
    Tab const* const tab = active_tab();
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    address = entry ? display_url(*entry) : std::string();
    caret = address.size();
    address_anchor = caret;
    address_undone.clear();
    address_redone.clear();
}

std::pair<std::size_t, std::size_t> Browser::Impl::address_range() const
{
    std::size_t const a = std::min(address_anchor, address.size());
    std::size_t const b = std::min(caret, address.size());
    return { std::min(a, b), std::max(a, b) };
}

void Browser::Impl::address_select_all()
{
    address_typing = false;
    address_anchor = 0;
    caret = address.size();
}

void Browser::Impl::address_remember()
{
    if (address_undone.size() >= 200)
        address_undone.erase(address_undone.begin());
    address_undone.push_back(AddressState { address, caret, address_anchor });
    address_redone.clear();
}

void Browser::Impl::address_replace(std::size_t from, std::size_t to, std::string_view with, bool typed)
{
    if (!(typed && address_typing && from == to))
        address_remember();
    address_typing = typed;
    address.replace(from, to - from, with);
    caret = from + with.size();
    address_anchor = caret;
}

bool Browser::Impl::address_undo(bool again)
{
    std::vector<AddressState>& from = again ? address_redone : address_undone;
    std::vector<AddressState>& into = again ? address_undone : address_redone;
    if (from.empty())
        return false;
    into.push_back(AddressState { address, caret, address_anchor });
    address_typing = false;
    address = std::move(from.back().text);
    caret = from.back().caret;
    address_anchor = from.back().anchor;
    from.pop_back();
    return true;
}

std::size_t Browser::Impl::address_step(std::size_t at, bool forward, bool word) const
{
    std::u32string const text = decode_utf8(address);
    std::size_t const index = decode_utf8(std::string_view(address).substr(0, std::min(at, address.size()))).size();
    std::size_t const to = forward ? (word ? field_edit::next_word_end(text, index) : field_edit::next_character(text, index))
                                   : (word ? field_edit::previous_word_start(text, index) : field_edit::previous_character(text, index));
    return utf8_of(text.substr(0, to)).size();
}

void Browser::Impl::address_move(std::size_t to, bool extend)
{
    address_typing = false;
    caret = std::min(to, address.size());
    if (!extend)
        address_anchor = caret;
}

std::size_t Browser::Impl::address_place_at(int x) const
{
    ChromeLayout const c = layout_chrome();
    Theme const& t = theme;
    int const text_left = c.address.x + t.border_width + t.padding + 2;
    std::u32string const text = decode_utf8(address);
    float const want = static_cast<float>(x - text_left);
    std::size_t best = 0;
    float best_distance = std::abs(want);
    for (std::size_t count = 1; count <= text.size(); ++count) {
        float const distance = std::abs(text_width_to(text, count, t.font_size) - want);
        if (distance < best_distance) {
            best_distance = distance;
            best = count;
        }
    }
    return utf8_of(text.substr(0, best)).size();
}

std::string Browser::Impl::completion_of(std::string const& typed, std::string const& url)
{
    if (!url.starts_with("https://") && !url.starts_with("http://"))
        return {};
    std::string_view shown = url;
    if (typed.find("://") == std::string::npos) {
        shown.remove_prefix(shown.find("://") + 3);
        if (shown.starts_with("www.") && !starts_with_ci(typed, "www."))
            shown.remove_prefix(4);
    }
    if (shown.size() <= typed.size() || !starts_with_ci(shown, typed))
        return {};
    std::size_t const scheme = shown.find("://");
    std::size_t const host_end = shown.find('/', scheme == std::string_view::npos ? 0 : scheme + 3);
    std::size_t const to = host_end == std::string_view::npos ? shown.size()
        : typed.size() <= host_end                            ? host_end + 1
                                                              : shown.size();
    return typed + std::string(shown.substr(typed.size(), to - typed.size()));
}

std::string_view Browser::Impl::address_shown(std::string_view url)
{
    if (std::size_t const scheme = url.find("://"); scheme != std::string_view::npos && (url.starts_with("http://") || url.starts_with("https://")))
        url.remove_prefix(scheme + 3);
    if (url.starts_with("www."))
        url.remove_prefix(4);
    return url;
}

void Browser::Impl::close_suggestions()
{
    if (!suggesting && suggestions.empty())
        return;
    suggesting = false;
    suggestions.clear();
    suggestion_chosen = 0;
    dirty.mark();
}

void Browser::Impl::suggest(bool may_complete)
{
    suggestions.clear();
    suggestion_chosen = 0;
    address_typed = address;
    std::string const typed = trim(address);
    if (!address_focus || typed.empty() || engine_self) {
        suggesting = false;
        leave_keyword();
        dirty.mark();
        return;
    }
    if (suggest_from_extension())
        return;
    // What the reader has the bar offer, and whether it writes ahead.
    Settings const set = settings();
    std::vector<HistorySuggestion> const visited
        = set.suggest_history ? history_store->suggest(typed, unix_now(), 8) : std::vector<HistorySuggestion>();
    std::string completed;
    if (set.complete_addresses && may_complete && caret == address.size() && !address_selected() && typed == address && !visited.empty())
        completed = completion_of(typed, visited.front().url);
    std::string const go_to = completed.empty() ? typed : completed;
    bool https_first = false;
    bool const asked_to_search = typed.starts_with("?");
    std::optional<net::Url> const as_address = asked_to_search ? std::nullopt : address_of(go_to, https_first);
    std::string const words = asked_to_search ? trim(typed.substr(1)) : typed;
    auto const search_row = [&] {
        Suggestion row;
        row.kind = Suggestion::Kind::Search;
        row.title = words;
        row.detail = set.search_url.empty() ? std::string("Search the web") : "Search with " + set.search_name;
        return row;
    };
    // An address already among the rows, however it was written there.
    auto const listed = [this](std::string const& url) {
        return std::any_of(suggestions.begin(), suggestions.end(), [&url](Suggestion const& row) {
            return row.kind != Suggestion::Kind::Search && ascii_ci_equals(address_shown(row.url), address_shown(url));
        });
    };
    // What Enter does: the address, or the search.
    if (as_address) {
        Suggestion row;
        row.kind = Suggestion::Kind::Go;
        row.url = go_to;
        row.title = go_to;
        // A page the reader has been to, by this very address: its name.
        for (HistorySuggestion const& page : visited) {
            if (ascii_ci_equals(address_shown(page.url), address_shown(go_to))) {
                row.detail = page.title;
                break;
            }
        }
        suggestions.push_back(std::move(row));
        // And the same words as a search, unless they can only be an address.
        if (typed.find("://") == std::string::npos && typed.find('/') == std::string::npos && !words.empty())
            suggestions.push_back(search_row());
    } else if (!words.empty()) {
        suggestions.push_back(search_row());
    }
    // The other tabs that answer it: to go to, not to open again.
    std::vector<std::string> wanted;
    {
        std::string word;
        for (char const c : words + " ") {
            if (c == ' ' || c == '\t') {
                if (!word.empty())
                    wanted.push_back(std::move(word));
                word.clear();
            } else {
                word += static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
            }
        }
    }
    std::size_t tabs_offered = 0;
    for (std::size_t i = 0; set.suggest_tabs && i < tabs.size() && tabs_offered < 3 && !wanted.empty(); ++i) {
        HistoryEntry const* const entry = tabs[i].current();
        if (i == active || !entry || is_about_blank(entry->url) || is_about_newtab(entry->url))
            continue;
        std::string text = display_url(*entry) + '\n' + tab_title(tabs[i]);
        for (char& c : text)
            c = static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
        if (!std::all_of(wanted.begin(), wanted.end(), [&text](std::string const& word) { return text.find(word) != std::string::npos; }))
            continue;
        Suggestion row;
        row.kind = Suggestion::Kind::Tab;
        row.url = display_url(*entry);
        row.title = tab_title(tabs[i]);
        row.detail = "Switch to this tab";
        row.tab = i;
        suggestions.push_back(std::move(row));
        ++tabs_offered;
    }
    // The bookmarks, then the pages visited, each address once.
    std::size_t marks_offered = 0;
    for (Bookmarks::Found const& found : bookmarks.search(words)) {
        if (!set.suggest_bookmarks || marks_offered >= 3 || suggestions.size() >= 8)
            break;
        if (found.node->folder || listed(found.node->url))
            continue;
        Suggestion row;
        row.kind = Suggestion::Kind::Bookmark;
        row.url = found.node->url;
        row.title = found.node->title.empty() ? found.node->url : found.node->title;
        row.detail = found.node->url;
        suggestions.push_back(std::move(row));
        ++marks_offered;
    }
    for (HistorySuggestion const& page : visited) {
        if (suggestions.size() >= 8)
            break;
        if (listed(page.url))
            continue;
        Suggestion row;
        row.kind = Suggestion::Kind::History;
        row.url = page.url;
        row.title = page.title.empty() ? page.url : page.title;
        row.detail = page.title.empty() ? std::string() : page.url;
        suggestions.push_back(std::move(row));
    }
    suggesting = !suggestions.empty();
    if (!completed.empty()) {
        // Written out after what was typed, and selected: the next
        // letter takes its place.
        address = completed;
        caret = typed.size();
        address_anchor = address.size();
        address_typed = typed;
        // A page this likely is about to be asked for: its connection is
        // opened now, once.
        if (bool first_try = false; std::optional<net::Url> const where = address_of(completed, first_try)) {
            Tab const* const tab = active_tab();
            if (preconnects && set.preconnect && preconnected.insert(where->host).second)
                loader.preconnect(*where, *where, false, tab ? std::string_view(tab->container) : std::string_view());
        }
    }
    dirty.mark();
}

void Browser::Impl::move_suggestion(int delta)
{
    if (!suggesting || suggestions.empty())
        return;
    std::size_t const count = suggestions.size();
    suggestion_chosen = (suggestion_chosen + count + static_cast<std::size_t>(delta < 0 ? count - 1 : 1)) % count;
    Suggestion const& row = suggestions[suggestion_chosen];
    address = suggestion_chosen == 0 ? address_typed : row.kind == Suggestion::Kind::Search ? row.title
        : row.kind == Suggestion::Kind::Extension                              ? row.detail
                                                                               : row.url;
    caret = address.size();
    address_anchor = caret;
    dirty.mark();
}

void Browser::Impl::accept_suggestion(std::size_t index, std::string_view disposition)
{
    if (index >= suggestions.size())
        return;
    Suggestion const row = suggestions[index];
    if (row.kind == Suggestion::Kind::Extension) {
        enter_keyword(row, disposition);
        return;
    }
    close_suggestions();
    blur_address();
    switch (row.kind) {
    case Suggestion::Kind::Tab:
        sync_address();
        if (row.tab < tabs.size())
            select_tab(row.tab);
        break;
    case Suggestion::Kind::Search: search_for(row.title); break;
    default: navigate(row.url); break;
    }
}

std::string Browser::Impl::suggestions_text() const
{
    std::string out;
    if (!suggesting)
        return out;
    for (std::size_t i = 0; i < suggestions.size(); ++i) {
        Suggestion const& row = suggestions[i];
        static constexpr char const* kinds[] = { "go", "search", "tab", "bookmark", "history", "extension" };
        std::string words = std::string(kinds[static_cast<int>(row.kind)]) + ": " + row.title;
        if (!row.detail.empty())
            words += " \xE2\x80\x94 " + row.detail;
        out += (i ? " | " : "") + (i == suggestion_chosen ? "[" + words + "]" : words);
    }
    return out;
}

void Browser::Impl::open(net::Url const& url, SentBy by)
{
    Tab* const tab = active_tab();
    if (!tab)
        return;
    if (pages_in_engines) {
        leave_script(*tab);
        may_show(*tab, url);
        tell_page(*tab, news::Open { url.serialize(), sender_told(by) });
        return;
    }
    HistoryEntry const* const current = tab->current();
    // A fragment on the current document scrolls; it does not reload.
    if (current && !current->internal && url.fragment
        && url.serialize(true) == current->final_url.serialize(true)) {
        // The page's own navigation to a fragment (HTML §7.4.2.3.3): its
        // URL moves and hashchange is fired, and its host hook makes the
        // history entry, the scroll and the address as below.
        if (tab->realm) {
            script_started = std::chrono::steady_clock::now();
            if (tab->realm->navigate(url))
                return;
        }
        HistoryEntry copy = *current;
        copy.url = url;
        copy.final_url = url;
        copy.scroll_y = 0;
        tab->history.resize(tab->index + 1);
        tab->history.push_back(std::move(copy));
        tab->index = tab->history.size() - 1;
        note_visit(*tab);
        scroll_to_fragment(*tab, *url.fragment);
        sync_address();
        dirty.mark();
        return;
    }
    queue(active, url, Mode::Push, false, std::nullopt, false, std::move(by));
}

void Browser::Impl::go(int delta)
{
    if (Tab* const tab = active_tab())
        go_in(*tab, delta);
}

std::shared_ptr<bindings::SessionHistory> const& Browser::Impl::session_of(Tab& tab)
{
    bool in_step = tab.session && tab.index < tab.history.size() && tab.history[tab.index].step == tab.session->step();
    for (std::size_t i = 0; in_step && i < tab.history.size(); ++i)
        in_step = tab.history[i].step >= 0 && (i == 0 || tab.history[i].step > tab.history[i - 1].step);
    if (in_step)
        return tab.session;
    // Entries that came from elsewhere: a session's, a closed or a copied
    // tab's. Each is a document of its own until it is shown.
    tab.session = std::make_shared<bindings::SessionHistory>(tab.history.empty() ? *net::parse_url("about:blank") : tab.history.front().final_url);
    for (std::size_t i = 0; i < tab.history.size(); ++i) {
        if (i > 0) {
            auto place = std::make_shared<bindings::HistoryPlace>();
            place->url = tab.history[i].final_url;
            place->document = std::make_shared<bindings::HistoryDocument>();
            tab.session->add(tab.session->top, std::move(place));
        }
        tab.history[i].step = tab.session->step();
    }
    if (tab.index < tab.history.size()) {
        tab.session->go_to(tab.history[tab.index].step);
        tab.session->top.current = tab.session->top.at(tab.session->step());
    }
    return tab.session;
}

void Browser::Impl::go_in(Tab& gone, int delta)
{
    Tab* const tab = &gone;
    if (tab->history.empty())
        return;
    if (pages_in_engines) {
        leave_script(*tab);
        tell_page(*tab, news::GoBy { delta });
        refresh_hover();
        return;
    }
    auto const target = static_cast<std::ptrdiff_t>(tab->index) + delta;
    if (target < 0 || target >= static_cast<std::ptrdiff_t>(tab->history.size()))
        return;
    std::shared_ptr<bindings::SessionHistory> const session = session_of(*tab);
    int const step = tab->history[static_cast<std::size_t>(target)].step;
    if (tab->realm && !tab->navigating && session->same_page(step)) {
        // The page's own document was shown there too: it stays, and is told
        // (popstate, hashchange), and its frames go where they were.
        dom::Document const* const shown = tab->document.get();
        net::Url const before = tab->current()->final_url;
        tab->current()->scroll_y = tab->scroll_y;
        tab->index = static_cast<std::size_t>(target);
        net::Url const now_at = tab->current()->final_url;
        // (The document is the one there, its title with it.)
        tab->current()->title = tab->history[static_cast<std::size_t>(target - delta)].title;
        address_changed(*tab, before, now_at, before.serialize(true) == now_at.serialize(true));
        tab->realm->go_to_step(step);
        if (tab->document.get() == shown && session->step() != step) {
            // (A frame's page asked the reader, who stays.)
            tab->index = static_cast<std::size_t>(target - delta);
            address_changed(*tab, now_at, before, before.serialize(true) == now_at.serialize(true));
        }
        sync_address();
        refresh_hover();
        dirty.mark();
        return;
    }
    if (!may_leave_page(*tab, false))
        return;
    if (HistoryEntry* const entry = tab->current())
        entry->scroll_y = tab->scroll_y;
    if (is_elsewhere(tab->history[static_cast<std::size_t>(target)])) {
        go_elsewhere(std::nullopt, delta);
        return;
    }
    tab->navigating.reset(); // a load on its way was for where the tab stood
    tab->coming_requests.reset();
    tab->index = static_cast<std::size_t>(target);
    session->go_to(step);
    session->top.current = session->top.at(step);
    navigation_dropped(*tab);
    tab->traversing = true;
    if (HistoryEntry const* const entry = tab->current(); entry && (entry->unloaded || entry->pushed)) {
        // A restored entry, or one a script pushed: its page is fetched
        // now, in place.
        tab->leave_agreed = true;
        queue(index_of(*tab), entry->url, Mode::Replace, false, std::nullopt, false, SentBy { entry->sent_by, entry->sent_by_opaque, entry->referrer });
        sync_address();
        return;
    }
    render(*tab);
    tab->status = "Done";
    sync_address();
    refresh_hover();
    dirty.mark();
}

}
