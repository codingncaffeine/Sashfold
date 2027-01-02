#include "ui/BrowserImpl.h"

namespace sashfold::ui {

std::vector<int> const& Browser::Impl::bookmark_widths() const
{
    if (bookmark_widths_at != bookmarks.changes() || bookmark_widths_scale != scale) {
        Theme const& t = theme;
        bookmark_widths_kept.clear();
        int const widest = bookmarks.bar_names() == BookmarksBarNames::Short ? t.bookmark_max_width / 2
            : bookmarks.bar_names() == BookmarksBarNames::Long               ? t.bookmark_max_width * 2
                                                                             : t.bookmark_max_width;
        int const icon = bar_shows_icon() ? t.tab_icon_size : 0;
        for (BookmarkNode const& node : bookmarks.bar().children) {
            if (node.separator) {
                bookmark_widths_kept.push_back(t.padding + std::max(1, t.border_width));
                continue;
            }
            bool const named = bar_shows_name(node);
            int const words = named ? static_cast<int>(text_width(decode_utf8(bookmark_label(node)), t.font_size) + 0.999f) : 0;
            int const wanted = t.padding + icon + (icon > 0 && named ? t.padding : 0) + words + t.padding;
            bookmark_widths_kept.push_back(std::clamp(wanted, 2 * t.padding + icon, std::max(2 * t.padding + icon, widest)));
        }
        bookmark_widths_at = bookmarks.changes();
        bookmark_widths_scale = scale;
    }
    return bookmark_widths_kept;
}

std::shared_ptr<Bitmap const> Browser::Impl::bookmark_icon(BookmarkNode const& node) const
{
    if (bookmark_icons_at != bookmarks.changes()) {
        bookmark_icons.clear();
        bookmark_icons_at = bookmarks.changes();
    }
    if (node.icon.empty())
        return nullptr;
    auto const found = bookmark_icons.find(node.id);
    if (found != bookmark_icons.end())
        return found->second;
    std::shared_ptr<Bitmap const> icon;
    if (node.icon.size() <= max_icon_bytes) {
        std::vector<std::uint8_t> const bytes(node.icon.begin(), node.icon.end());
        if (std::optional<Bitmap> decoded = decode_image_bytes(bytes, theme.tab_icon_size))
            icon = std::make_shared<Bitmap const>(std::move(*decoded));
    }
    bookmark_icons.emplace(node.id, icon);
    return icon;
}

HistoryEntry const* Browser::Impl::bookmarkable_entry() const
{
    Tab const* const tab = active_tab();
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    return entry && entry->error.empty() ? entry : nullptr;
}

bool Browser::Impl::page_bookmarked() const
{
    HistoryEntry const* const entry = bookmarkable_entry();
    return entry && bookmarks.find_url(entry->final_url.serialize()) != nullptr;
}

void Browser::Impl::bookmark_page()
{
    Tab* const tab = active_tab();
    HistoryEntry const* const entry = bookmarkable_entry();
    if (!tab || !entry)
        return;
    std::string const where = entry->final_url.serialize();
    if (BookmarkNode const* const marked = bookmarks.find_url(where)) {
        bookmarks.remove(marked->id);
        say_status(*tab, "Bookmark removed");
    } else {
        auto const now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        std::uint64_t const made = bookmarks.add_bookmark(Bookmarks::bar_id, tab_title(*tab), where, static_cast<std::int64_t>(now));
        if (made != 0 && tab->favicon) {
            std::vector<std::uint8_t> const png = encode_png(*tab->favicon);
            bookmarks.set_icon(made, std::string(png.begin(), png.end()));
        }
        say_status(*tab, "Bookmarked: it is on the bookmarks bar");
    }
    refresh_hover();
    dirty.mark();
}

void Browser::Impl::toggle_bookmarks_bar()
{
    bookmarks.set_bar_mode(bookmarks.bar_mode() == BookmarksBarMode::Never ? BookmarksBarMode::Always : BookmarksBarMode::Never);
    if (Tab* const tab = active_tab()) {
        say_status(*tab, bookmarks.bar_mode() == BookmarksBarMode::Never ? "The bookmarks bar is hidden"
                : bookmarks.bar().children.empty()                       ? "The bookmarks bar is shown once it holds a bookmark (Ctrl+D)"
                                                                         : "The bookmarks bar is shown");
    }
    refresh_hover();
    dirty.mark();
}

void Browser::Impl::open_bookmark(std::uint64_t id, bool in_a_tab_of_its_own)
{
    BookmarkNode const* const node = bookmarks.find(id);
    std::optional<net::Url> const url = node && !node->folder ? net::parse_url(node->url) : std::nullopt;
    if (!url)
        return;
    if (in_a_tab_of_its_own)
        open_in_new_tab(*url);
    else
        open(*url);
}

std::vector<Browser::Impl::MenuItem> Browser::Impl::bookmark_menu_items(std::vector<BookmarkNode> const& nodes, std::size_t from)
{
    std::vector<MenuItem> items;
    for (std::size_t i = from; i < nodes.size(); ++i) {
        BookmarkNode const& node = nodes[i];
        if (node.separator) {
            // A line in the menu too, but never first, last or doubled.
            if (!items.empty() && !items.back().separator()) {
                items.push_back({});
                items.back().bookmark = node.id;
            }
            continue;
        }
        std::string label = bookmark_label(node);
        if (label.size() > 60)
            label = label.substr(0, 57) + "...";
        if (node.folder) {
            MenuItem folder = menu_item(std::move(label), {}, {});
            folder.children = bookmark_menu_items(node.children, 0);
            if (folder.children.empty())
                folder.children.push_back(menu_item("Empty", {}, {}, false));
            folder.bookmark = node.id;
            items.push_back(std::move(folder));
        } else {
            items.push_back(menu_item(std::move(label), {}, [this, id = node.id] { open_bookmark(id, false); }));
            items.back().bookmark = node.id;
        }
    }
    while (!items.empty() && items.back().separator())
        items.pop_back();
    return items;
}

void Browser::Impl::press_bookmark_under(Hover what, std::size_t index, int button)
{
    ChromeLayout const c = layout_chrome();
    if (what == Hover::BookmarksOverflow) {
        open_bar_overflow(c);
        return;
    }
    if (index >= c.bookmark_ids.size())
        return;
    BookmarkNode const* const node = bookmarks.find(c.bookmark_ids[index]);
    if (!node || node->separator)
        return;
    if (node->folder) {
        open_bar_folder(c, index);
        return;
    }
    open_bookmark(node->id, button == 2);
}

void Browser::Impl::open_bar_overflow(ChromeLayout const& c)
{
    if (c.bookmarks_overflow.is_empty())
        return;
    open_menu(bookmark_menu_items(bookmarks.bar().children, c.bookmark_items.size()), c.bookmarks_overflow.right(),
        c.bookmarks_overflow.bottom(), true);
    if (!menus.empty())
        menus.back().bookmark_folder = Bookmarks::bar_id;
}

void Browser::Impl::open_bar_folder(ChromeLayout const& c, std::size_t index)
{
    BookmarkNode const* const node = index < c.bookmark_ids.size() ? bookmarks.find(c.bookmark_ids[index]) : nullptr;
    if (!node || !node->folder)
        return;
    std::uint64_t const folder = node->id;
    std::vector<MenuItem> items = bookmark_menu_items(node->children, 0);
    if (items.empty())
        items.push_back(menu_item("Empty", {}, {}, false));
    open_menu(std::move(items), c.bookmark_items[index].x, c.bookmark_items[index].bottom());
    if (!menus.empty())
        menus.back().bookmark_folder = folder;
}

void Browser::Impl::press_to_carry(BookmarkCarry held, int x, int y)
{
    held.press_x = x;
    held.press_y = y;
    held.x = x;
    held.y = y;
    carry = std::move(held);
}

std::optional<std::pair<std::string, std::string>> Browser::Impl::page_to_bookmark(Impl const& shell, Tab const& tab)
{
    HistoryEntry const* const entry = tab.current();
    if (!entry || !entry->error.empty())
        return std::nullopt;
    return std::make_pair(shell.tab_title(tab), entry->final_url.serialize());
}

Rect Browser::Impl::address_mark(ChromeLayout const& c) const
{
    Tab const* const tab = active_tab();
    if (address_focus || !tab || !page_to_bookmark(*this, *tab))
        return {};
    Theme const& t = theme;
    int const dot = std::max(4, t.address_height / 4);
    return Rect { c.address.x, c.address.y, t.border_width + 2 * t.padding + 2 + dot, c.address.height };
}

bool Browser::Impl::folder_is_within(std::uint64_t folder, std::uint64_t node) const
{
    if (folder == node)
        return true;
    for (BookmarkNode const* const above : bookmarks.path_of(folder)) {
        if (above->id == node)
            return true;
    }
    return false;
}

std::optional<std::pair<std::string, std::string>> Browser::Impl::link_dragged(std::vector<std::pair<std::string, std::string>> const& data)
{
    std::string where;
    std::string name;
    for (auto const& [type, value] : data) {
        if (type == "text/uri-list" && where.empty()) {
            std::size_t from = 0;
            while (from < value.size()) {
                std::size_t end = value.find('\n', from);
                if (end == std::string::npos)
                    end = value.size();
                std::string line = value.substr(from, end - from);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                    line.pop_back();
                if (!line.empty() && line.front() != '#') {
                    where = std::move(line);
                    break;
                }
                from = end + 1;
            }
        } else if (type == "text/x-moz-url" && name.empty()) {
            if (std::size_t const cut = value.find('\n'); cut != std::string::npos) {
                name = value.substr(cut + 1);
                if (std::size_t const more = name.find('\n'); more != std::string::npos)
                    name.resize(more);
                while (!name.empty() && name.back() == '\r')
                    name.pop_back();
            }
        } else if (type == "text/html" && name.empty()) {
            // A link's own markup, <a href="…">its words</a>, whatever
            // the program put before it.
            std::size_t const tag = value.find("<a ");
            std::size_t const open = tag == std::string::npos ? tag : value.find('>', tag);
            std::size_t const close = open == std::string::npos ? open : value.find("</a>", open);
            if (close != std::string::npos && value.find('<', open + 1) == close)
                name = value.substr(open + 1, close - open - 1);
        }
    }
    std::optional<net::Url> const url = where.empty() ? std::nullopt : net::parse_url(where);
    if (!url || (url->scheme != "http" && url->scheme != "https" && url->scheme != "file" && url->scheme != "data"))
        return std::nullopt;
    return std::make_pair(name.empty() || name == where ? std::string() : name, where);
}

bool Browser::Impl::on_bookmarks_page(Tab const& tab)
{
    HistoryEntry const* const entry = tab.current();
    return entry && entry->error.empty() && entry->url.scheme == "about" && entry->url.serialize_path() == "bookmarks";
}

bool Browser::Impl::page_link_over_bookmarks(int x, int y, std::vector<std::pair<std::string, std::string>> const& data)
{
    bool const ours = carry && carry->from == BookmarkCarry::From::Page;
    if (carry && !ours)
        return false;
    ChromeLayout const c = layout_chrome();
    bool over = !c.bookmarks_bar.is_empty() && c.bookmarks_bar.contains(x, y);
    for (std::size_t l = 0; ours && !over && l < c.menus.size(); ++l)
        over = c.menus[l].box.contains(x, y);
    if (!over) {
        if (ours)
            end_carry();
        return false;
    }
    if (!ours) {
        BookmarkCarry held;
        held.from = BookmarkCarry::From::Page;
        held.under_way = true;
        Tab const* const front = active_tab();
        for (auto const& [type, value] : data) {
            if (type == own_bookmark_format && front && on_bookmarks_page(*front)) {
                std::uint64_t id = 0;
                auto const [end, error] = std::from_chars(value.data(), value.data() + value.size(), id);
                if (error == std::errc() && end == value.data() + value.size() && id != Bookmarks::bar_id
                    && id != Bookmarks::other_id && bookmarks.find(id))
                    held.id = id;
            }
        }
        if (held.id == 0) {
            std::optional<std::pair<std::string, std::string>> const link = link_dragged(data);
            if (!link)
                return false;
            held.title = link->first;
            held.url = link->second;
        }
        press_to_carry(std::move(held), x, y);
    }
    carry->x = x;
    carry->y = y;
    aim_carry();
    dirty.mark();
    return true;
}

bool Browser::Impl::carry_moved(int x, int y)
{
    if (!carry || carry->from == BookmarkCarry::From::Page)
        return false;
    BookmarkCarry& held = *carry;
    if (!held.under_way) {
        int const threshold = static_cast<int>(std::lround(4 * scale));
        int const dx = x - held.press_x;
        int const dy = y - held.press_y;
        if (std::abs(dx) < threshold && std::abs(dy) < threshold)
            return false;
        // A folder pressed on the bar has its menu open under it: going
        // down is going into the menu, and only a move along the bar or
        // away from the menu picks the folder up.
        if (held.folder_button && dy > 0 && 2 * dy >= std::abs(dx)) {
            carry.reset();
            return false;
        }
        // A tab is picked up for the bar once the pointer has left the strip.
        if (held.from == BookmarkCarry::From::Tab && layout_chrome().tab_strip.contains(x, y))
            return false;
        held.under_way = true;
        if (held.from != BookmarkCarry::From::Menu)
            close_menus();
        else if (!menus.empty())
            held.opened = menus.front().bookmark_folder == Bookmarks::bar_id ? carry_overflow : menus.front().bookmark_folder;
        menu_press_button = 0;
        pressed = Hover::None;
    }
    held.x = x;
    held.y = y;
    // Out of the window: what has an address goes on as the desktop's,
    // for another program or the desktop itself to take.
    if ((x < 0 || y < 0 || x >= width || y >= height) && drag_out_starter) {
        BookmarkNode const* const node = held.id != 0 ? bookmarks.find(held.id) : nullptr;
        std::string const where = node ? node->url : held.url;
        std::string const name = node ? bookmark_label(*node) : held.title;
        if (!where.empty()) {
            platform::Window::DragOut out;
            out.data.emplace_back("text/uri-list", where);
            out.data.emplace_back("text/x-moz-url", where + "\n" + name);
            out.data.emplace_back("text/plain", where);
            out.copy = true;
            end_carry();
            start_drag_out(out);
            return true;
        }
    }
    aim_carry();
    dirty.mark();
    return true;
}

void Browser::Impl::aim_carry()
{
    BookmarkCarry& held = *carry;
    int const x = held.x;
    int const y = held.y;
    ChromeLayout const c = layout_chrome();
    Theme const& t = theme;
    BookmarkNode const* const moving = held.id != 0 ? bookmarks.find(held.id) : nullptr;
    if (held.id != 0 && !moving) {
        end_carry(); // taken away meanwhile
        return;
    }
    held.over = BookmarkCarry::Over::Nothing;
    held.into = false;
    held.mark = Rect {};
    std::uint64_t rest = 0;
    int const line = std::max(2, 2 * t.border_width);
    auto const aim = [&](std::uint64_t folder, std::size_t at, bool into, Rect mark) {
        // A folder goes neither into itself nor below itself; its copy may.
        if (moving && moving->folder && !held.copies && folder_is_within(folder, moving->id))
            return;
        held.over = BookmarkCarry::Over::Folder;
        held.folder = folder;
        held.at = at;
        held.into = into;
        held.mark = mark;
    };
    bool in_menu = false;
    for (std::size_t l = std::min(c.menus.size(), menus.size()); l-- > 0 && !in_menu;) {
        MenuBox const& box = c.menus[l];
        if (!box.box.contains(x, y) || box.rows.empty())
            continue;
        in_menu = true;
        // The row under the pointer; above the first or below the last, that one.
        std::size_t row = box.rows.size() - 1;
        for (std::size_t i = 0; i < box.rows.size(); ++i) {
            if (y < box.rows[i].bottom()) {
                row = i;
                break;
            }
        }
        if (row >= menus[l].items.size())
            break;
        MenuItem const& item = menus[l].items[row];
        Rect const r = box.rows[row];
        if (item.bookmark == 0) {
            // The one row of an empty folder's menu: into that folder.
            if (menus[l].bookmark_folder != 0 && menus[l].bookmark_folder != Bookmarks::bar_id && menus[l].items.size() == 1)
                aim(menus[l].bookmark_folder, 0, true, r);
            break;
        }
        BookmarkNode const* const node = bookmarks.find(item.bookmark);
        BookmarkNode const* const parent = bookmarks.parent_of(item.bookmark);
        if (!node || !parent)
            break;
        auto const index = static_cast<std::size_t>(node - parent->children.data());
        if (node->folder && y >= r.y + r.height / 4 && y < r.bottom() - r.height / 4) {
            aim(node->id, node->children.size(), true, r);
        } else {
            bool const after = y >= r.y + r.height / 2;
            aim(parent->id, index + (after ? 1 : 0), false,
                Rect { r.x + t.padding, (after ? r.bottom() : r.y) - line / 2, std::max(0, r.width - 2 * t.padding), line });
        }
    }
    bool const on_bar = !in_menu && !c.bookmarks_bar.is_empty() && c.bookmarks_bar.contains(x, y);
    if (on_bar) {
        std::vector<BookmarkNode> const& children = bookmarks.bar().children;
        std::size_t const shown = std::min(c.bookmark_items.size(), children.size());
        int const gap = t.padding / 2;
        int const inset = std::max(2, c.bookmarks_bar.height / 6);
        if (!c.bookmarks_overflow.is_empty() && x >= c.bookmarks_overflow.x - gap) {
            // The chevrons: to the bar's end, among those that do not fit.
            aim(Bookmarks::bar_id, children.size(), true, c.bookmarks_overflow);
            rest = carry_overflow;
        } else {
            std::optional<std::size_t> place = shown;
            for (std::size_t i = 0; i < shown; ++i) {
                Rect const& item = c.bookmark_items[i];
                if (x >= item.right() + (gap + 1) / 2)
                    continue;
                BookmarkNode const& node = children[i];
                if (node.folder && x >= item.x + item.width / 4 && x < item.right() - item.width / 4) {
                    // The middle of a folder: into it, and held there its menu opens.
                    aim(node.id, node.children.size(), true, item);
                    rest = node.id;
                    place.reset();
                } else {
                    place = x < item.x + item.width / 2 ? i : i + 1;
                }
                break;
            }
            if (place) {
                int const at_x = *place < shown ? c.bookmark_items[*place].x - (gap + 1) / 2
                    : shown > 0                  ? c.bookmark_items[shown - 1].right() + gap / 2
                                                 : t.padding;
                aim(Bookmarks::bar_id, *place, false,
                    Rect { std::max(0, at_x - line / 2), c.bookmarks_bar.y + inset, line, std::max(1, c.bookmarks_bar.height - 2 * inset) });
            }
        }
    } else if (!in_menu && moving && !moving->folder && !moving->separator) {
        // One of the reader's bookmarks may be opened by where it is let
        // go: over a tab in that tab, over the strip in a new one, over
        // the page in the tab in front.
        for (std::size_t i = 0; i < c.tabs.size() && held.over == BookmarkCarry::Over::Nothing; ++i) {
            if (c.tabs[i].contains(x, y)) {
                held.over = BookmarkCarry::Over::Tab;
                held.tab = i;
                held.mark = c.tabs[i];
            }
        }
        if (held.over == BookmarkCarry::Over::Nothing && (c.tab_strip.contains(x, y) || c.new_tab_button.contains(x, y))) {
            held.over = BookmarkCarry::Over::TabStrip;
            held.mark = c.new_tab_button;
        } else if (held.over == BookmarkCarry::Over::Nothing && c.content.contains(x, y)) {
            held.over = BookmarkCarry::Over::Page;
        }
    }
    if (rest != held.rests_on) {
        held.rests_on = rest;
        held.rests_since = script_now();
    }
    // A menu open for the carrying shuts when the pointer has gone on
    // along the bar, off the folder it hangs from.
    if (on_bar && !menus.empty() && rest != held.opened) {
        close_menus();
        carry->opened = 0;
    }
}

std::optional<double> Browser::Impl::next_carry_ms() const
{
    if (!carrying() || carry->rests_on == 0 || carry->opened == carry->rests_on)
        return std::nullopt;
    return std::max(0.0, carry->rests_since + carry_opens_after_ms - script_now());
}

bool Browser::Impl::advance_carry()
{
    if (!carrying() || carry->rests_on == 0 || carry->opened == carry->rests_on
        || script_now() < carry->rests_since + carry_opens_after_ms)
        return false;
    ChromeLayout const c = layout_chrome();
    std::uint64_t const folder = carry->rests_on;
    if (folder == carry_overflow) {
        open_bar_overflow(c);
    } else {
        for (std::size_t i = 0; i < c.bookmark_ids.size(); ++i) {
            if (c.bookmark_ids[i] == folder)
                open_bar_folder(c, i);
        }
    }
    carry->opened = folder;
    dirty.mark();
    return true;
}

void Browser::Impl::refresh_bookmarks_pages()
{
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        Tab& tab = tabs[i];
        if (!on_bookmarks_page(tab))
            continue;
        if (pages_in_engines) {
            if (tab.engine)
                tell_page(tab, news::Act { news::Act::What::RefreshBookmarks });
            continue;
        }
        if (tab.navigating || std::any_of(pending.begin(), pending.end(), [i](Pending const& load) { return load.tab == i; }))
            continue;
        if (std::optional<net::Url> const view = net::parse_url(bookmarks_view_address(bookmarks_request_of(tab.current()->url.query))))
            queue(i, *view, Mode::Replace);
    }
}

void Browser::Impl::end_carry()
{
    if (!carry)
        return;
    bool const was_under_way = carry->under_way;
    carry.reset();
    if (was_under_way) {
        close_menus();
        refresh_hover();
        dirty.mark();
    }
}

void Browser::Impl::drop_carry()
{
    BookmarkCarry const held = std::move(*carry);
    carry.reset();
    if (!held.under_way) {
        switch (held.from) {
        case BookmarkCarry::From::Bar:
            if (!held.folder_button && hover == Hover::Bookmark)
                open_bookmark(held.id, held.opens_in_tab);
            break;
        case BookmarkCarry::From::Menu:
            if (hover == Hover::MenuRow && hover_level == held.menu_level && hover_index == held.menu_row
                && held.menu_level < menus.size() && held.menu_row < menus[held.menu_level].items.size()
                && menus[held.menu_level].items[held.menu_row].bookmark == held.id)
                choose_menu_item_at(held.menu_level, held.menu_row, false);
            break;
        case BookmarkCarry::From::Address:
            if (!address_focus)
                focus_address(true);
            break;
        case BookmarkCarry::From::Tab:
        case BookmarkCarry::From::Page: break;
        }
        return;
    }
    close_menus();
    BookmarkNode const* const moving = held.id != 0 ? bookmarks.find(held.id) : nullptr;
    std::optional<net::Url> const leads_to = moving ? net::parse_url(moving->url) : std::nullopt;
    switch (held.over) {
    case BookmarkCarry::Over::Folder:
        if (moving) {
            if (held.copies)
                bookmarks.copy(held.id, held.folder, held.at);
            else
                bookmarks.move(held.id, held.folder, held.at);
        } else if (held.id == 0 && !held.url.empty()) {
            auto const now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            std::uint64_t const made = bookmarks.add_bookmark(held.folder, held.title.empty() ? held.url : held.title, held.url,
                static_cast<std::int64_t>(now), held.at);
            // The icon of the page in front when it is that page.
            Tab const* const front = active_tab();
            if (made != 0 && front && front->favicon && front->current() && front->current()->final_url.serialize() == held.url) {
                std::vector<std::uint8_t> const png = encode_png(*front->favicon);
                bookmarks.set_icon(made, std::string(png.begin(), png.end()));
            }
        }
        break;
    case BookmarkCarry::Over::Tab:
        if (leads_to && held.tab < tabs.size()) {
            select_tab(held.tab);
            open(*leads_to);
        }
        break;
    case BookmarkCarry::Over::TabStrip:
        if (leads_to)
            open_in_front(*leads_to);
        break;
    case BookmarkCarry::Over::Page:
        if (leads_to)
            open(*leads_to);
        break;
    case BookmarkCarry::Over::Nothing: break;
    }
    if (held.over == BookmarkCarry::Over::Folder)
        refresh_bookmarks_pages();
    refresh_hover();
    dirty.mark();
}

std::string Browser::Impl::carry_text() const
{
    if (!carry)
        return {};
    if (!carry->under_way)
        return "pressed";
    std::string out;
    switch (carry->over) {
    case BookmarkCarry::Over::Nothing: out = "nowhere"; break;
    case BookmarkCarry::Over::Folder: {
        BookmarkNode const* const folder = bookmarks.find(carry->folder);
        std::string const name = carry->folder == Bookmarks::bar_id ? "bar" : carry->folder == Bookmarks::other_id ? "other"
            : folder                                                         ? "[" + bookmark_label(*folder) + "]"
                                                                             : "?";
        out = (carry->into ? "into " : "") + name + " " + std::to_string(carry->at);
        break;
    }
    case BookmarkCarry::Over::Tab: out = "tab " + std::to_string(carry->tab + 1); break;
    case BookmarkCarry::Over::TabStrip: out = "new tab"; break;
    case BookmarkCarry::Over::Page: out = "page"; break;
    }
    return carry->copies ? out + " (copy)" : out;
}

void Browser::Impl::paint_carry()
{
    if (!carrying())
        return;
    BookmarkCarry const& held = *carry;
    Theme const& t = theme;
    int const ring = std::max(2, 2 * t.border_width);
    if (held.over == BookmarkCarry::Over::Folder && !held.into && !held.mark.is_empty()) {
        frame.fill_round_rect(held.mark, std::min(held.mark.width, held.mark.height) / 2, t.accent);
    } else if (held.over != BookmarkCarry::Over::Nothing && !held.mark.is_empty()) {
        frame.fill_round_box(held.mark, t.button_corner_radius, ring, t.accent, Color::rgba(0, 0, 0, 0));
    }
    // What is carried: its icon and its name on a chip below the pointer.
    BookmarkNode const* const node = held.id != 0 ? bookmarks.find(held.id) : nullptr;
    if (held.id != 0 && !node)
        return;
    bool const separator = node && node->separator;
    bool const folder = node && node->folder;
    std::u32string label = decode_utf8(separator ? std::string("Separator") : node ? bookmark_label(*node)
            : !held.title.empty()                                                 ? held.title
                                                                                  : held.url);
    int const item_height = std::max(1, t.bookmarks_bar_height - t.padding);
    float const widest = static_cast<float>(2 * t.bookmark_max_width);
    label = ellipsize(label, widest, t.font_size);
    int const chip_width = t.padding + t.tab_icon_size + t.padding + static_cast<int>(text_width(label, t.font_size) + 0.999f) + t.padding;
    Rect chip { held.x + static_cast<int>(std::lround(12 * scale)), held.y + static_cast<int>(std::lround(16 * scale)), chip_width, item_height };
    chip.x = std::clamp(chip.x, 0, std::max(0, width - chip.width));
    chip.y = std::clamp(chip.y, 0, std::max(0, height - chip.height));
    frame.fill_round_box(chip, t.button_corner_radius, t.border_width, t.popup_border, t.popup_background);
    Rect const icon { chip.x + t.padding, chip.y + (chip.height - t.tab_icon_size) / 2, t.tab_icon_size, t.tab_icon_size };
    std::shared_ptr<Bitmap const> picture = node && !folder && !separator ? bookmark_icon(*node) : nullptr;
    if (!node) {
        Tab const* const front = active_tab();
        if (front && front->favicon && front->current() && front->current()->final_url.serialize() == held.url)
            picture = front->favicon;
    }
    if (picture)
        frame.draw_scaled(*picture, icon);
    else
        draw_icon(frame, folder ? Icon::Folder : Icon::Page, icon, t.tab_icon_size, t.popup_text);
    draw_text(frame, label, static_cast<float>(icon.right() + t.padding), centered_baseline(chip, t.font_size), t.font_size, t.popup_text);
}

void Browser::Impl::open_bookmark_menu(std::size_t index, int x, int y)
{
    ChromeLayout const c = layout_chrome();
    if (index >= c.bookmark_ids.size())
        return;
    std::uint64_t const id = c.bookmark_ids[index];
    BookmarkNode const* const node = bookmarks.find(id);
    if (!node)
        return;
    std::vector<MenuItem> items;
    if (node->separator) {
        items.push_back(menu_item("Remove separator", {}, [this, id] {
            bookmarks.remove(id);
            refresh_bookmarks_pages();
            refresh_hover();
            dirty.mark();
        }));
        items.push_back({});
        items.push_back(menu_item("Manage bookmarks", "Ctrl+Shift+O", [this] { open_bookmarks_page(); }));
        open_menu(std::move(items), x + 1, y + 1);
        return;
    }
    if (!node->folder) {
        items.push_back(menu_item("Open", {}, [this, id] { open_bookmark(id, false); }));
        items.push_back(menu_item("Open in new tab", {}, [this, id] { open_bookmark(id, true); }));
        items.push_back({});
    }
    items.push_back(menu_item("Edit\xe2\x80\xa6", {}, [this, id] { open_bookmarks_page(id); }));
    items.push_back(menu_item("Remove", {}, [this, id] {
        bookmarks.remove(id);
        refresh_bookmarks_pages();
        refresh_hover();
        dirty.mark();
    }));
    items.push_back({});
    items.push_back(menu_item("Manage bookmarks", "Ctrl+Shift+O", [this] { open_bookmarks_page(); }));
    open_menu(std::move(items), x + 1, y + 1);
}

void Browser::Impl::open_bookmarks_bar_menu(int x, int y)
{
    std::vector<MenuItem> items;
    items.push_back(menu_item(page_bookmarked() ? "Remove this page's bookmark" : "Bookmark this page", "Ctrl+D",
        [this] { bookmark_page(); }, can_bookmark_page()));
    items.push_back({});
    auto const mode = [&](char const* label, BookmarksBarMode which) {
        MenuItem item = menu_item(label, {}, [this, which] {
            bookmarks.set_bar_mode(which);
            refresh_hover();
            dirty.mark();
        });
        item.checked = bookmarks.bar_mode() == which;
        return item;
    };
    items.push_back(mode("Always show the bar", BookmarksBarMode::Always));
    items.push_back(mode("Show it on the new-tab page only", BookmarksBarMode::NewTab));
    items.push_back(mode("Never show it", BookmarksBarMode::Never));
    items.push_back({});
    items.push_back(menu_item("Manage bookmarks", "Ctrl+Shift+O", [this] { open_bookmarks_page(); }));
    open_menu(std::move(items), x + 1, y + 1);
}

void Browser::Impl::open_bookmarks_page(std::optional<std::uint64_t> editing)
{
    std::optional<net::Url> const page
        = net::parse_url(editing ? "about:bookmarks?edit=" + std::to_string(*editing) : std::string("about:bookmarks"));
    if (!page)
        return;
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        HistoryEntry const* const entry = tabs[i].current();
        if (entry && entry->url.scheme == "about" && entry->url.serialize_path() == "bookmarks") {
            select_tab(i);
            queue(i, *page, Mode::Replace);
            return;
        }
    }
    Tab const* const from = active_tab();
    open_tab_beside(from ? from->container : std::string(), *page, active, true);
}

void Browser::Impl::open_own_page(std::string const& its_address)
{
    std::optional<net::Url> const page = net::parse_url(its_address);
    if (!page)
        return;
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        HistoryEntry const* const entry = tabs[i].current();
        if (entry && entry->url.scheme == "about" && entry->url.serialize_path() == page->serialize_path()) {
            select_tab(i);
            queue(i, *page, Mode::Replace);
            return;
        }
    }
    Tab const* const from = active_tab();
    open_tab_beside(from ? from->container : std::string(), *page, active, true);
}

std::string Browser::Impl::open_download(DownloadEntry const& entry, platform::OpenAs how)
{
    if (!entry.error.empty() || entry.path.empty())
        return entry.file_name + " was not saved, so there is nothing to open.";
    if (!file_opener)
        return "There is no desktop here to open " + entry.file_name + " with.";
    // (The desktop answers on a thread of its own, or not at all.)
    file_opener(entry.path, how, [answers = desktop_answers, name = entry.file_name, how](bool taken) {
        if (taken)
            return;
        std::lock_guard<std::mutex> const lock(answers->mutex);
        answers->refused.push_back(how == platform::OpenAs::File ? "Your desktop did not open " + name + "."
                                                                 : "Your desktop did not show " + name + " in its folder.");
    });
    return how == platform::OpenAs::File ? "Asked your desktop to open " + entry.file_name + "."
                                          : "Asked your desktop to show " + entry.file_name + " in its folder.";
}

bool Browser::Impl::hear_desktop()
{
    if (engine_self)
        return false;
    std::vector<std::string> refused;
    {
        std::lock_guard<std::mutex> const lock(desktop_answers->mutex);
        refused.swap(desktop_answers->refused);
    }
    if (refused.empty())
        return false;
    if (Tab* const tab = active_tab())
        say_status(*tab, refused.back());
    dirty.mark();
    return true;
}

bool Browser::Impl::desktop_answers_waiting() const
{
    if (engine_self)
        return false;
    std::lock_guard<std::mutex> const lock(desktop_answers->mutex);
    return !desktop_answers->refused.empty();
}

std::string Browser::Impl::bookmarks_document(net::Url const& url, HistoryEntry& entry, std::size_t tab_index, bool own_page)
{
    BookmarksRequest request = bookmarks_request_of(url.query);
    // An address that asks for something to be done is not one to come
    // back to, whether it was done or, asked from elsewhere, was not.
    bool const asked = request.acts();
    if (!own_page && request.acts()) {
        BookmarksRequest looked_at;
        looked_at.in = request.in;
        looked_at.search = request.search;
        looked_at.transfer = request.transfer;
        looked_at.order = request.order;
        request = std::move(looked_at);
    }
    BookmarksNotice notice;
    notice.words = std::move(bookmarks_notice);
    bookmarks_notice.clear();
    // How often an address was gone to, for a list in that order.
    Bookmarks::VisitCount const visits = [this](std::string const& visited) {
        return history_store ? std::uint64_t { history_store->visit_count(visited) } : std::uint64_t { 0 };
    };

    // A removal can be taken back, from the notice that tells of it.
    if (std::string said = apply_bookmarks_request(request, bookmarks, visits); !said.empty()) {
        notice.words = std::move(said);
        if (request.remove && bookmarks.can_undo_remove()) {
            std::string const back = bookmarks_view_address(request);
            notice.link_words = "Undo";
            notice.link_address = back + (back.find('?') == std::string::npos ? "?" : "&") + "undo=1";
        }
    }

    if (request.open_all) {
        BookmarkNode const* const folder = bookmarks.find(*request.open_all);
        std::size_t opened = 0;
        std::string const container = tab_index < tabs.size() ? tabs[tab_index].container : std::string();
        // Behind the page, in the folder's order; never more than thirty.
        for (std::size_t i = 0; folder && folder->folder && i < folder->children.size() && opened < 30; ++i) {
            BookmarkNode const& child = folder->children[i];
            std::optional<net::Url> const where = child.folder ? std::nullopt : net::parse_url(child.url);
            if (!where)
                continue;
            pending_windows.push_back(PendingWindow { container, *where, tab_index, false, nullptr });
            ++opened;
        }
        notice.words = opened == 0 ? "There is no bookmark in that folder to open."
                                   : "Opened " + std::to_string(opened) + (opened == 1 ? " bookmark in a tab." : " bookmarks in tabs.");
    }

    BookmarksSurroundings surroundings;
    bool const looks_around = request.transfer || request.import_from || request.restore;
    if (looks_around) {
        if (!bookmark_sources_home.empty())
            surroundings.sources = find_bookmark_sources(bookmark_sources_home, downloads_directory);
        surroundings.backups = list_bookmark_backups(bookmark_backups_directory);
    }

    auto const brought_in = [this](std::optional<std::size_t> came, std::string const& from) {
        if (!came)
            return "That cannot be read as bookmarks: " + from;
        // (What was here already is not brought in again, and is said.)
        std::size_t const here = bookmarks.already_here();
        if (*came == 0 && here > 0)
            return "Nothing new in " + from + ": " + (here == 1 ? "its one bookmark is" : "all " + std::to_string(here) + " of its bookmarks are") + " here already.";
        if (*came == 0)
            return "No bookmarks were found in " + from + ".";
        return "Brought in " + std::to_string(*came) + (*came == 1 ? " bookmark from " : " bookmarks from ") + from
            + (here > 0 ? "; " + std::to_string(here) + " more " + (here == 1 ? "was" : "were") + " here already." : ".");
    };
    if (request.import_from) {
        // Only a source this machine was just found to hold: the key is a
        // path, and no other path is read for the asking.
        auto const found = std::find_if(surroundings.sources.begin(), surroundings.sources.end(),
            [&](BookmarkSource const& source) { return source.key == *request.import_from; });
        if (found == surroundings.sources.end()) {
            notice.words = "That is not among the places found on this machine.";
        } else {
            notice.words = brought_in(import_bookmark_source(found->key, bookmarks),
                found->browser.empty() ? found->detail : found->browser + " (" + found->detail + ")");
        }
    }
    if (request.import_path) {
        std::string const path = trim(*request.import_path);
        notice.words = path.empty() ? std::string("Name the bookmarks file to bring in, by its full path.")
                                    : brought_in(import_bookmark_source(path, bookmarks), path);
    }
    if (request.choose_file) {
        // The system's file chooser, the shell's to open; its answer
        // comes back as the address that names the file (hear_chooser).
        ask_for_files(tab_index, { .what = asks::ChooseFiles::For::BookmarksFile });
    }
    if (request.export_file || request.export_json) {
        // Into the downloads folder, and onto the list of downloads:
        // where the reader finds it, and can have its folder shown.
        std::string const text = request.export_json ? bookmarks.to_json() : bookmarks.to_netscape_html();
        std::string const name = "bookmarks-" + today() + (request.export_json ? ".json" : ".html");
        if (downloads_directory.empty()) {
            notice.words = "There is no downloads folder to write the file into.";
        } else {
            DownloadResult const saved
                = save_download(downloads_directory, name, std::vector<std::uint8_t>(text.begin(), text.end()), url, "");
            note_download(saved, name, {}, request.export_json ? "application/json" : "text/html", text.size());
            if (saved.error.empty()) {
                notice.words = "Written out as " + saved.file_name + " in " + downloads_directory + ".";
                notice.link_words = "Show it in Downloads";
                notice.link_address = "about:downloads";
            } else {
                notice.words = "The bookmarks file could not be written: " + saved.error;
            }
        }
    }
    if (request.backup_now) {
        WallTime const now = wall_clock ? wall_clock() : local_now();
        char time[16];
        std::snprintf(time, sizeof time, "%02d%02d%02d", now.hour % 100, now.minute % 100, now.second % 100);
        notice.words = keep_bookmark_backup_now(bookmark_backups_directory, bookmarks.to_json(), today(), time, bookmarks.backups_kept())
            ? "A copy of your bookmarks as they stand was kept."
            : "The copy could not be written.";
        surroundings.backups = list_bookmark_backups(bookmark_backups_directory);
    }
    if (request.backups_kept)
        surroundings.backups = list_bookmark_backups(bookmark_backups_directory);
    if (request.restore) {
        auto const found = std::find_if(surroundings.backups.begin(), surroundings.backups.end(),
            [&](BookmarkBackup const& backup) { return backup.key == *request.restore; });
        std::optional<std::string> const text
            = found == surroundings.backups.end() ? std::nullopt : read_bookmark_backup(bookmark_backups_directory, found->key);
        std::optional<Bookmarks> held = text ? Bookmarks::from_json(*text) : std::nullopt;
        if (!held) {
            notice.words = "That copy cannot be read.";
            request.restore.reset();
        } else if (request.sure) {
            // What stands now is kept first, so that this can be taken back.
            if (!keep_bookmarks_before_restore(bookmark_backups_directory, bookmarks.to_json(), today())) {
                notice.words = "Nothing was put back: the bookmarks as they stand could not be copied first.";
            } else {
                bookmarks.replace_with(std::move(*held));
                notice.words = "Put back the bookmarks of " + found->when
                    + ". As they stood until now, they are kept among the copies below.";
                surroundings.backups = list_bookmark_backups(bookmark_backups_directory);
            }
            request.restore.reset();
        }
        // Not yet sure: the page asks, with the copy named.
    }

    if (asked) {
        if (std::optional<net::Url> const view = net::parse_url(bookmarks_view_address(request))) {
            entry.url = *view;
            entry.final_url = *view;
        }
    }
    refresh_hover();
    dirty.mark();
    return bookmarks_page(bookmarks, request, notice, surroundings, visits);
}

}
